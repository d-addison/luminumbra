#include "native_recovery_fixture.h"

#include "persistence/CreatedWorldArtifacts.h"
#include "persistence/RecoveryDurability.h"
#include "persistence/SaveTransaction.h"
#include "persistence/WorldSaveService.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Luminumbra::Test::NativeRecovery {
namespace fs = std::filesystem;
namespace P = Luminumbra::Persistence;

namespace {

constexpr std::string_view kPlant = "chunks/region/plant-entities.json";
constexpr std::string_view kIdentities = "chunks/region/plant-identities.json";
constexpr std::string_view kWorld = "world_info.json";
constexpr std::string_view kAether = "aether_state.efs";

const std::array<CaseDefinition, 6> kDefinitions{{
    // The index already matches the committed bytes when recovery is cut at its restoration
    // completion barrier, so nothing is rewritten for it. The payload is still uncommitted.
    // Recovery must positively re-complete the matching index before touching the payload.
    {Case::MatchingRestore,
     true,
     "update",
     false,
     true,
     "crash-before-restoration-completion",
     false,
     P::kSnapshotIndexRelativePath,
     kWorld,
     Expect::Before,
     Expect::Changed},
    // Members created by the interrupted transaction are absent before and at the cut.
    {Case::AbsentCreate,
     true,
     "absent",
     false,
     true,
     "crash-artifact-removed",
     false,
     kPlant,
     kIdentities,
     Expect::Absent,
     Expect::Absent},
    // The commit stops before the index is replaced; the payload already holds the
    // uncommitted bytes, and recovery must roll the transaction back.
    {Case::AbortPreviousCommit,
     true,
     "update",
     false,
     false,
     "before-replace",
     false,
     P::kSnapshotIndexRelativePath,
     kWorld,
     Expect::Before,
     Expect::Changed},
    // The first creation stops before the index exists; the payload was already created and
    // recovery must remove it again.
    {Case::AbortInitialCreation,
     false,
     "create",
     false,
     false,
     "before-replace",
     false,
     P::kSnapshotIndexRelativePath,
     kWorld,
     Expect::Absent,
     Expect::Changed},
    // Committed members are durable; cleanup stops before the journal is retired.
    {Case::CleanupCommittedJournal,
     true,
     "update",
     false,
     false,
     "commit-point",
     true,
     P::kSnapshotIndexRelativePath,
     kWorld,
     Expect::Changed,
     Expect::Changed},
    // Cleanup stops at the journal directory retirement barrier.
    {Case::CleanupDirectoryRetirement,
     true,
     "update",
     false,
     false,
     "journal-unlinked",
     true,
     P::kSnapshotIndexRelativePath,
     kWorld,
     Expect::Changed,
     Expect::Changed},
}};

constexpr std::array<std::string_view, 6> kCaseNames{"matching_restore",
                                                     "absent_create",
                                                     "abort_previous_commit",
                                                     "abort_initial_creation",
                                                     "cleanup_committed_journal",
                                                     "cleanup_directory_retirement"};

bool SafeRelative(const std::string& name) {
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos ||
        name.find(':') != std::string::npos)
        return false;
    for (const auto& part : fs::path(name))
        if (part == ".." || part == "." || part.empty())
            return false;
    return true;
}

void Fail(Errors& errors, std::string message) {
    errors.push_back(std::move(message));
}

// Same raw digest the recovery qualification worker uses for its members.
bool FixtureDigest(const fs::path& root,
                   std::string_view name,
                   P::MemberDigest& out,
                   std::string& error) {
    if (P::hash_file(root / std::string(name), out.bytes, out.fnv64, out.present, nullptr))
        return true;
    error = "Cannot hash fixture member " + std::string(name);
    return false;
}

// Mirrors the worker's publication: two payload members, plus two created members in the
// absent scenario, and a created-root transaction in the create scenario.
bool Publish(const fs::path& root,
             const CaseDefinition& definition,
             bool seed,
             bool abort_operation,
             Errors& errors) {
    const bool creation = definition.scenario == "create";
    const bool absent = !seed && definition.scenario == "absent";
    P::CreatedWorldArtifacts artifacts;
    if (creation)
        artifacts.bind_existing_root(root);
    P::SaveTransaction transaction(
        root, seed ? 1 : 2, {}, FixtureDigest, creation ? &artifacts : nullptr);
    std::vector<std::string> names{std::string(kAether), std::string(kWorld)};
    if (absent) {
        names.emplace_back(kPlant);
        names.emplace_back(kIdentities);
    }
    if (!transaction.begin(&errors) || !transaction.protect(names, &errors))
        return false;
    const auto write = [&](std::string_view name, const char* bytes) {
        return creation ? P::WorldSaveService::write_file_durably(
                              root / std::string(name), bytes, &errors, &artifacts)
                        : P::WorldSaveService::write_member_bytes(
                              root, std::string(name), bytes, &errors);
    };
    if (!write(kAether, seed ? "aether-seed" : "aether-new") ||
        !write(kWorld, seed ? "world-seed" : "world-new") ||
        (absent && (!write(kPlant, "created-new") || !write(kIdentities, "identity-new"))))
        return false;
    if (abort_operation) {
        transaction.abort(&errors);
        return errors.empty();
    }
    return transaction.commit(&errors) && errors.empty();
}

// ---------------------------------------------------------------------------------------
// The in-process interruption. Once the cut is reached every later step throws, so the
// transaction object's own automatic rollback cannot change the interrupted state.
// ---------------------------------------------------------------------------------------

HoldObserver& ActiveHoldObserver() {
    static HoldObserver observer = nullptr;
    return observer;
}

// Lab guest only. An external controller kills or resets the machine here.
[[noreturn]] void BlockUntilInterrupted() {
    for (;;) {
#if defined(_WIN32)
        ::Sleep(INFINITE);
#else
        ::pause();
#endif
    }
}

struct Cut {
    fs::path root;
    std::string_view step;
    Interrupt mode = Interrupt::Fault;
    ExternalTrace* trace = nullptr;
    bool reached = false;
    bool dead = false;
    TreeImage at_cut;
    std::vector<std::string> steps;

    void observe(std::string_view name, const fs::path& path) {
        if (dead)
            throw std::runtime_error("interrupted process takes no further step");
        // Staging and relocation fire the same hooks; only the member under test counts.
        if ((name == "before-replace" || name == "crash-before-restoration-completion") &&
            path != P::snapshot_index_path(root))
            return;
        if (name == "crash-artifact-removed" && path != root / std::string(kPlant))
            return;
        steps.emplace_back(name);
        if (name != step || reached)
            return;
        reached = true;
        at_cut = CaptureTree(root);
        Errors ignored;
        if (trace)
            trace->append("cut_reached", name, ignored);
        if (mode == Interrupt::Hold && ActiveHoldObserver() != nullptr) {
            // Test seam: report the hold, then behave as the killed process.
            ActiveHoldObserver()(name);
        } else if (mode == Interrupt::Hold) {
            BlockUntilInterrupted();
        }
        dead = true;
        throw std::runtime_error("interrupted at " + std::string(name));
    }
};

Cut*& ActiveCut() {
    static thread_local Cut* current = nullptr;
    return current;
}

class ScopedCut {
public:
    explicit ScopedCut(Cut& cut) {
        ActiveCut() = &cut;
        P::set_snapshot_step_hook_for_testing(
            +[](const char* name, const fs::path& path) { ActiveCut()->observe(name, path); });
    }
    ~ScopedCut() {
        P::set_snapshot_step_hook_for_testing(nullptr);
        ActiveCut() = nullptr;
    }
    ScopedCut(const ScopedCut&) = delete;
    ScopedCut& operator=(const ScopedCut&) = delete;
};

fs::path OracleSave(const FixturePaths& paths) {
    return paths.trace / "oracle" / "save";
}

std::string Describe(const TreeImage& image) {
    std::string out;
    for (const auto& [path, member] : image)
        out += path + "=" + std::to_string(member.length) + ":" + member.digest + " ";
    return out;
}

bool PrepareDirectories(const FixturePaths& paths, bool volume_must_be_empty, Errors& errors) {
    std::error_code ec;
    if (ExternalTrace::Inside(paths.trace, paths.volume) ||
        ExternalTrace::Inside(paths.volume, paths.trace)) {
        Fail(errors, "the external trace and the private volume must be disjoint");
        return false;
    }
    fs::create_directories(paths.trace, ec);
    if (ec) {
        Fail(errors, "cannot create the external trace directory");
        return false;
    }
    if (volume_must_be_empty) {
        fs::create_directories(paths.volume, ec);
        if (ec || !fs::is_empty(paths.volume, ec) || ec) {
            Fail(errors, "the private volume must start empty");
            return false;
        }
    }
    return true;
}

bool PreparePhase(Case id, const FixturePaths& paths, Errors& errors) {
    const auto& definition = Definition(id);
    if (!PrepareDirectories(paths, true, errors))
        return false;
    std::error_code ec;
    if (fs::exists(paths.trace / "external-trace.jsonl", ec) ||
        fs::exists(paths.trace / "oracle", ec)) {
        Fail(errors, "the external trace directory already holds a fixture");
        return false;
    }
    ExternalTrace trace(paths.trace, paths.volume);
    if (!trace.usable(errors) || !trace.append("prepare_started", CaseName(id), errors))
        return false;

    // The oracle comes first, from identical inputs, in an ordinary directory of its own.
    const auto oracle = OracleSave(paths);
    fs::create_directories(oracle, ec);
    if (ec) {
        Fail(errors, "cannot create the oracle directory");
        return false;
    }
    Errors oracle_errors;
    bool built = true;
    if (definition.seeded)
        built = Publish(oracle, definition, true, false, oracle_errors);
    if (built)
        built = Publish(oracle, definition, false, !definition.oracle_commits, oracle_errors);
    if (!built || P::journal_pending(oracle)) {
        for (auto& message : oracle_errors)
            Fail(errors, "oracle: " + message);
        Fail(errors, "the uninterrupted oracle did not complete");
        return false;
    }
    std::string error;
    const auto oracle_image = CaptureTree(oracle);
    if (!WriteImage(paths.trace / "oracle" / "image", oracle_image, error)) {
        Fail(errors, error);
        return false;
    }
    if (!trace.append("oracle_ready", Describe(oracle_image), errors))
        return false;

    // Then the volume: committed seed content, or nothing for a first creation.
    if (definition.seeded && !Publish(paths.volume, definition, true, false, errors)) {
        Fail(errors, "cannot seed the private volume");
        return false;
    }
    const auto before = CaptureTree(paths.volume);
    if (!WriteImage(paths.trace / "before", before, error)) {
        Fail(errors, error);
        return false;
    }
    return trace.append("seeded", Describe(before), errors);
}

// Creates, flushes and removes a file, so that on NTFS the metadata log is written through the
// removals before it. A no-op result elsewhere: POSIX syncs the directory itself.
bool FlushRemovals(const fs::path& directory) {
#if defined(_WIN32)
    const auto barrier = directory / "red-control-barrier.tmp";
    std::FILE* file = ::_wfopen(barrier.c_str(), L"wb");
    if (file == nullptr)
        return false;
    bool ok =
        std::fputc('x', file) == 'x' && std::fflush(file) == 0 && ::_commit(::_fileno(file)) == 0;
    ok = (std::fclose(file) == 0) && ok;
    std::error_code ec;
    return fs::remove(barrier, ec) && !ec && ok;
#else
    const int handle = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY);
    if (handle < 0)
        return false;
    const bool ok = ::fsync(handle) == 0;
    return (::close(handle) == 0) && ok;
#endif
}

// The red control. The interrupted transaction is already unwound, so nothing holds the journal.
bool BreakCommitPoint(const fs::path& volume, Errors& errors) {
    std::error_code ec;
    const auto journal = P::journal_directory(volume);
    fs::remove_all(journal, ec);
    std::vector<fs::path> evidence;
    for (fs::directory_iterator it(volume, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().generic_string().starts_with("journal.receipts."))
            evidence.push_back(it->path());
    }
    for (const auto& path : evidence)
        fs::remove_all(path, ec);
    const bool flushed = FlushRemovals(volume) && (!fs::is_directory(journal.parent_path(), ec) ||
                                                   FlushRemovals(journal.parent_path()));
    if (!flushed || P::journal_pending(volume)) {
        Fail(errors, "cannot break the commit point");
        return false;
    }
    return true;
}

bool ArmPhase(Case id,
              Interrupt interrupt,
              CommitPoint commit_point,
              const FixturePaths& paths,
              Errors& errors) {
    const auto& definition = Definition(id);
    ExternalTrace trace(paths.trace, paths.volume);
    if (!trace.usable(errors))
        return false;
    const auto events = trace.events();
    const auto independence = CheckOracleIndependence(OracleSave(paths), paths.volume, events);
    if (!independence.empty()) {
        Fail(errors, independence);
        return false;
    }
    if (std::find(events.begin(), events.end(), "seeded") == events.end()) {
        Fail(errors, "the volume was not prepared");
        return false;
    }
    if (!trace.append("arming", CaseName(id), errors))
        return false;

    const auto stop = [&](std::string_view step, bool recover, Interrupt mode) {
        Cut cut;
        cut.root = paths.volume;
        cut.step = step;
        cut.mode = mode;
        cut.trace = &trace;
        {
            const ScopedCut scoped(cut);
            try {
                Errors ignored;
                if (recover)
                    P::recover_pending_journal(paths.volume, &ignored);
                else
                    Publish(paths.volume, definition, false, definition.abort_operation, ignored);
            } catch (const std::exception&) {
                // The cut itself, or a later step of the dead process.
            }
        }
        if (!cut.reached) {
            Fail(errors, "the cut at " + std::string(step) + " was never reached");
            return false;
        }
        // A dead process changes nothing: the state at the cut is the state left behind.
        if (CaptureTree(paths.volume) != cut.at_cut) {
            Fail(errors, "state changed after the cut at " + std::string(step));
            return false;
        }
        return true;
    };
    const bool broken = commit_point == CommitPoint::Broken;
    // A broken commit point is held only after the cut has unwound and the evidence is gone.
    const auto at_cut = broken ? Interrupt::Fault : interrupt;
    if (definition.cut_during_recovery) {
        // The first stop only leaves the journal that recovery then replays. It is always an
        // in-process fault, so a lab hold lands on the recovery-time cut and nowhere else.
        if (!stop("before-replace", false, Interrupt::Fault) ||
            !stop(definition.cut_step, true, at_cut))
            return false;
    } else if (!stop(definition.cut_step, false, at_cut)) {
        return false;
    }
    if (broken) {
        if (!BreakCommitPoint(paths.volume, errors) ||
            !trace.append(kCommitPointBrokenEvent, definition.cut_step, errors))
            return false;
        if (interrupt == Interrupt::Hold) {
            if (ActiveHoldObserver() == nullptr)
                BlockUntilInterrupted();
            ActiveHoldObserver()(definition.cut_step);
        }
    }
    return trace.append("armed", definition.cut_step, errors);
}

bool InspectPhase(Case id, const FixturePaths& paths, Errors& errors) {
    ExternalTrace trace(paths.trace, paths.volume);
    if (!trace.usable(errors))
        return false;
    // Read only: nothing here writes below the volume.
    const auto interrupted = CaptureTree(paths.volume);
    const bool pending = P::journal_pending(paths.volume);
    TreeImage before;
    TreeImage oracle;
    std::string error;
    if (!ReadImage(paths.trace / "before", before, error) ||
        !ReadImage(paths.trace / "oracle" / "image", oracle, error)) {
        Fail(errors, error);
        return false;
    }
    if (!WriteImage(paths.trace / "interrupted", interrupted, error)) {
        Fail(errors, error);
        return false;
    }
    const auto reason = CheckInterruptedPreconditions(id, before, interrupted, oracle, pending);
    if (!reason.empty()) {
        Fail(errors, reason);
        return false;
    }
    return trace.append("inspected", Describe(interrupted), errors);
}

bool RetryPhase(Case id, const FixturePaths& paths, Errors& errors) {
    const auto& definition = Definition(id);
    ExternalTrace trace(paths.trace, paths.volume);
    if (!trace.usable(errors) || !trace.append("retry_started", CaseName(id), errors))
        return false;
    TreeImage oracle;
    std::string error;
    if (!ReadImage(paths.trace / "oracle" / "image", oracle, error)) {
        Fail(errors, error);
        return false;
    }
    P::detail::RecoveryBarrierProbe probe;
    P::RecoveryOutcome first = P::RecoveryOutcome::NothingToDo;
    Errors recovery_errors;
    {
        const P::detail::ScopedRecoveryBarrierProbe observing(probe);
        first = P::recover_pending_journal(paths.volume, &recovery_errors);
    }
    const bool outcome_ok = definition.oracle_commits
                                ? (first == P::RecoveryOutcome::DiscardedStale ||
                                   first == P::RecoveryOutcome::NothingToDo)
                                : first == P::RecoveryOutcome::RolledBack;
    if (!outcome_ok || !recovery_errors.empty()) {
        Fail(errors, "retry did not complete recovery");
        for (auto& message : recovery_errors)
            Fail(errors, message);
        return false;
    }
    if (P::recover_pending_journal(paths.volume, nullptr) != P::RecoveryOutcome::NothingToDo ||
        P::journal_pending(paths.volume)) {
        Fail(errors, "recovery was not idempotent");
        return false;
    }
    const auto after = CaptureTree(paths.volume);
    if (!WriteImage(paths.trace / "after", after, error)) {
        Fail(errors, error);
        return false;
    }
    if (const auto difference = CompareWithOracle(oracle, after); !difference.empty()) {
        Fail(errors, "after-retry tree differs from the oracle: " + difference);
        return false;
    }
    // Index before payload, and a positive completion of the index even without a rewrite.
    // Only the rollback cases settle members; cleanup retires a committed journal.
    if (!definition.oracle_commits) {
        if (probe.truncated()) {
            Fail(errors, "barrier trace truncated");
            return false;
        }
#if defined(_WIN32)
        constexpr bool kWindows = true;
#else
        constexpr bool kWindows = false;
#endif
        if (const auto reason = P::detail::CheckRecoveryBarrierTrace(probe.events(), kWindows);
            !reason.empty()) {
            Fail(errors, "barrier trace invalid: " + std::string(reason));
            return false;
        }
        if (definition.index_at_cut == Expect::Before) {
            bool completed = false;
            for (const auto& event : probe.events())
                completed = completed ||
                            (event.role == P::detail::RecoveryMemberRole::Index &&
                             event.barrier == P::detail::RecoveryBarrier::RestorationComplete &&
                             event.succeeded);
            if (!completed) {
                Fail(errors, "a matching index was not positively re-completed");
                return false;
            }
        }
    }
    return trace.append("retry_complete", Describe(after), errors);
}

} // namespace

std::string_view CaseName(Case id) {
    return kCaseNames[static_cast<std::size_t>(id)];
}

std::optional<Case> ParseCase(std::string_view name) {
    for (const auto id : kAllCases)
        if (CaseName(id) == name)
            return id;
    return std::nullopt;
}

std::string_view PhaseName(Phase phase) {
    constexpr std::array<std::string_view, 4> names{"prepare", "arm", "inspect", "retry"};
    return names[static_cast<std::size_t>(phase)];
}

std::optional<Phase> ParsePhase(std::string_view name) {
    for (const auto phase : {Phase::Prepare, Phase::Arm, Phase::Inspect, Phase::Retry})
        if (PhaseName(phase) == name)
            return phase;
    return std::nullopt;
}

const CaseDefinition& Definition(Case id) {
    return kDefinitions[static_cast<std::size_t>(id)];
}

std::string DigestHex(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i, hash >>= 4)
        out[static_cast<std::size_t>(i)] = digits[hash & 0xF];
    return out;
}

TreeImage CaptureTree(const fs::path& root) {
    TreeImage image;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
    if (ec)
        return image;
    for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec)
            break;
        std::error_code status;
        if (!it->is_regular_file(status) || status)
            continue;
        std::ifstream in(it->path(), std::ios::binary);
        MemberImage member;
        member.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        member.length = member.bytes.size();
        member.digest = DigestHex(member.bytes);
        image[fs::relative(it->path(), root, status).generic_string()] = std::move(member);
    }
    return image;
}

namespace {
// The images may live in the guest that is about to be reset, where a stream flush only
// reaches the cache. The Linux model keeps its images outside the guest and is unchanged.
bool CommitImageFile([[maybe_unused]] const fs::path& path) {
#if defined(_WIN32)
    std::FILE* file = ::_wfopen(path.c_str(), L"r+b");
    if (file == nullptr)
        return false;
    const bool ok = ::_commit(::_fileno(file)) == 0;
    return (std::fclose(file) == 0) && ok;
#else
    return true;
#endif
}
} // namespace

bool WriteImage(const fs::path& directory, const TreeImage& image, std::string& error) {
    std::error_code ec;
    if (fs::exists(directory, ec)) {
        error = "an image already exists: " + directory.filename().string();
        return false;
    }
    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& [path, member] : image) {
        if (!SafeRelative(path)) {
            error = "unsafe member path";
            return false;
        }
        const auto file = directory / "files" / path;
        fs::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(member.bytes.data(), static_cast<std::streamsize>(member.bytes.size()));
        out.close();
        if (!out.good() || !CommitImageFile(file)) {
            error = "cannot persist member " + path;
            return false;
        }
        manifest.push_back({{"path", path}, {"length", member.length}, {"digest", member.digest}});
    }
    fs::create_directories(directory, ec);
    std::ofstream out(directory / "manifest.json", std::ios::binary | std::ios::trunc);
    out << manifest.dump(1) << "\n";
    out.close();
    if (!out.good() || !CommitImageFile(directory / "manifest.json")) {
        error = "cannot persist the image manifest";
        return false;
    }
    return true;
}

bool ReadImage(const fs::path& directory, TreeImage& image, std::string& error) {
    image.clear();
    std::ifstream in(directory / "manifest.json", std::ios::binary);
    if (!in) {
        error = "missing image manifest: " + directory.filename().string();
        return false;
    }
    const auto manifest = nlohmann::json::parse(in, nullptr, false);
    if (!manifest.is_array()) {
        error = "malformed image manifest";
        return false;
    }
    for (const auto& item : manifest) {
        if (!item.is_object() || !item.contains("path") || !item["path"].is_string() ||
            !item.contains("length") || !item["length"].is_number_unsigned() ||
            !item.contains("digest") || !item["digest"].is_string()) {
            error = "malformed image record";
            return false;
        }
        const auto path = item["path"].get<std::string>();
        if (!SafeRelative(path)) {
            error = "unsafe member path";
            return false;
        }
        std::ifstream file(directory / "files" / path, std::ios::binary);
        MemberImage member;
        member.bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        member.length = member.bytes.size();
        member.digest = DigestHex(member.bytes);
        // The persisted facts must still describe the persisted bytes.
        if (member.length != item["length"].get<std::uint64_t>() ||
            member.digest != item["digest"].get<std::string>()) {
            error = "image member does not match its record: " + path;
            return false;
        }
        image.emplace(path, std::move(member));
    }
    return true;
}

bool ExternalTrace::Inside(const fs::path& child, const fs::path& parent) {
    std::error_code ec;
    const auto a = fs::weakly_canonical(child, ec);
    if (ec)
        return true; // unresolvable: refuse rather than guess
    const auto b = fs::weakly_canonical(parent, ec);
    if (ec)
        return true;
    auto ai = a.begin();
    for (auto bi = b.begin(); bi != b.end(); ++bi, ++ai)
        if (ai == a.end() || *ai != *bi)
            return false;
    return true;
}

ExternalTrace::ExternalTrace(const fs::path& trace_directory, const fs::path& volume)
    : m_file(trace_directory / "external-trace.jsonl")
    , m_outside(!Inside(trace_directory, volume) && !Inside(volume, trace_directory)) {
    std::error_code ec;
    if (m_outside && fs::exists(m_file, ec))
        m_sequence = events().size();
}

bool ExternalTrace::usable(Errors& errors) const {
    if (!m_outside)
        Fail(errors, "the external trace must live outside the private volume");
    return m_outside;
}

bool ExternalTrace::append(std::string_view event, std::string_view detail, Errors& errors) {
    if (!usable(errors))
        return false;
    nlohmann::json line{
        {"seq", ++m_sequence}, {"event", std::string(event)}, {"detail", std::string(detail)}};
    const auto text = line.dump() + "\n";
    std::FILE* file = std::fopen(m_file.string().c_str(), "ab");
    bool ok = file != nullptr;
    if (ok) {
        ok =
            std::fwrite(text.data(), 1, text.size(), file) == text.size() && std::fflush(file) == 0;
#if defined(_WIN32)
        ok = ok && ::_commit(::_fileno(file)) == 0;
#else
        ok = ok && ::fsync(::fileno(file)) == 0;
#endif
        ok = (std::fclose(file) == 0) && ok;
    }
    if (!ok)
        Fail(errors, "cannot append to the external trace");
    return ok;
}

std::vector<std::string> ExternalTrace::events() const {
    std::vector<std::string> out;
    std::ifstream in(m_file, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        const auto parsed = nlohmann::json::parse(line, nullptr, false);
        if (parsed.is_object() && parsed.contains("event") && parsed["event"].is_string())
            out.push_back(parsed["event"].get<std::string>());
    }
    return out;
}

void SetHoldObserverForTesting(HoldObserver observer) {
    ActiveHoldObserver() = observer;
}

bool RunPhase(
    Case id, Phase phase, Interrupt interrupt, const FixturePaths& paths, Errors& errors) {
    return RunPhase(id, phase, interrupt, CommitPoint::Sound, paths, errors);
}

bool RunPhase(Case id,
              Phase phase,
              Interrupt interrupt,
              CommitPoint commit_point,
              const FixturePaths& paths,
              Errors& errors) {
    try {
        switch (phase) {
            case Phase::Prepare:
                return PreparePhase(id, paths, errors);
            case Phase::Arm:
                return ArmPhase(id, interrupt, commit_point, paths, errors);
            case Phase::Inspect:
                return InspectPhase(id, paths, errors);
            case Phase::Retry:
                return RetryPhase(id, paths, errors);
        }
    } catch (const std::exception& error) {
        Fail(errors, std::string("phase failed: ") + error.what());
        return false;
    }
    Fail(errors, "unknown phase");
    return false;
}

std::string CheckOracleIndependence(const fs::path& oracle_save,
                                    const fs::path& volume,
                                    const std::vector<std::string>& trace_events) {
    std::error_code ec;
    if (oracle_save.empty() || ExternalTrace::Inside(oracle_save, volume) ||
        ExternalTrace::Inside(volume, oracle_save) || fs::equivalent(oracle_save, volume, ec))
        return "oracle-not-independent";
    // A tree that still carries recovery state was interrupted, not generated.
    if (P::journal_pending(oracle_save))
        return "oracle-not-independent";
    const auto ready = std::find(trace_events.begin(), trace_events.end(), "oracle_ready");
    const auto cut = std::find_if(trace_events.begin(), trace_events.end(), [](const auto& event) {
        return event == "arming" || event == "armed" || event == "cut_reached";
    });
    if (ready == trace_events.end() || (cut != trace_events.end() && cut < ready))
        return "oracle-after-cut";
    return {};
}

std::string CheckInterruptedPreconditions(Case id,
                                          const TreeImage& before,
                                          const TreeImage& interrupted,
                                          const TreeImage& oracle,
                                          bool recovery_pending) {
    const auto& definition = Definition(id);
    const std::string index(definition.index_member);
    const std::string payload(definition.payload_member);
    // Evidence that must outlive the cut: the journal, or receipts, absent from the oracle.
    bool retained = false;
    for (const auto& [path, member] : interrupted)
        retained = retained || !oracle.contains(path);
    if (!recovery_pending || !retained)
        return "retired-before-retry";
    const auto check = [&](const std::string& path, Expect expect, bool is_index) -> std::string {
        const auto now = interrupted.find(path);
        const auto then = before.find(path);
        switch (expect) {
            case Expect::Absent:
                if (then != before.end() || now != interrupted.end())
                    return is_index ? "index-survived-absent-case" : "payload-survived-absent-case";
                return {};
            case Expect::Before:
                if (now == interrupted.end() || then == before.end() ||
                    now->second.digest != then->second.digest ||
                    now->second.length != then->second.length)
                    return is_index ? "precondition-index" : "precondition-payload";
                return {};
            case Expect::Changed:
                if (now == interrupted.end() ||
                    (then != before.end() && now->second.digest == then->second.digest))
                    return is_index ? "precondition-index" : "precondition-payload";
                return {};
        }
        return "precondition-index";
    };
    // For a first creation the index goes first, so it is already absent at the cut and only
    // the committed tree (empty) is the reference.
    if (auto reason = check(index, definition.index_at_cut, true); !reason.empty())
        return reason;
    return check(payload, definition.payload_at_cut, false);
}

std::string CompareWithOracle(const TreeImage& oracle, const TreeImage& after) {
    for (const auto& [path, member] : oracle) {
        const auto found = after.find(path);
        if (found == after.end())
            return "missing " + path;
        if (found->second.bytes != member.bytes)
            return "bytes " + path;
    }
    for (const auto& [path, member] : after)
        if (!oracle.contains(path))
            return "extra " + path;
    return {};
}

} // namespace Luminumbra::Test::NativeRecovery
