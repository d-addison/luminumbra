#pragma once

// Independent fixtures for native recovery qualification.
//
// A fixture prepares one of six recovery cuts on a private volume, arms the cut, lets the
// caller inspect the interrupted state, and then retries recovery. Four phases, each of which
// may run in its own process:
//
//   Prepare  build the uninterrupted oracle from the same inputs, then seed the volume
//   Arm      drive the save to its cut and leave the interruption in place
//   Inspect  read-only: confirm the case's preconditions and retain the interrupted image
//   Retry    recover, then compare the result with the oracle byte for byte
//
// The external trace and every persisted image live outside the volume. The oracle is built
// from identical inputs before the cut and never from the interrupted tree. This library has
// no VM, signal or reset operation: the in-process interruption is a fault that makes every
// later step fail, which is how the safe tests exercise the guest. The lab guest adds an
// externally controlled hold that is never registered as a default test.
//
// Batch D (the recovery controller) drives the same phases through the guest's command line.
// Its per-case manifest names the index and payload members whose barriers are qualified.
//
// The same phases run in Linux and in Windows (MSVC, UCRT64) guests; RetryPhase selects the
// barrier family of the platform it was built for. Nothing here qualifies a platform: only an
// external lab run does. A broken commit point (CommitPoint::Broken) is the red control that
// each Windows cell needs before its honest run counts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Test::NativeRecovery {

enum class Case : std::uint8_t {
    MatchingRestore,
    AbsentCreate,
    AbortPreviousCommit,
    AbortInitialCreation,
    CleanupCommittedJournal,
    CleanupDirectoryRetirement
};

inline constexpr std::array<Case, 6> kAllCases{Case::MatchingRestore,
                                               Case::AbsentCreate,
                                               Case::AbortPreviousCommit,
                                               Case::AbortInitialCreation,
                                               Case::CleanupCommittedJournal,
                                               Case::CleanupDirectoryRetirement};

// Names match the case list in the evidence tooling.
std::string_view CaseName(Case id);
std::optional<Case> ParseCase(std::string_view name);

enum class Interrupt : std::uint8_t {
    Fault, // in-process: after the cut every later step fails; safe for ordinary tests
    Hold   // lab only: block at the cut until an external controller interrupts the process
};

// Sound: production order. Broken: right after the cut, the journal and every retained receipt
// are durably removed, as if the commit point had been acknowledged before its barriers. A lab
// that cannot see this loses the only evidence recovery has, so Inspect must refuse it.
enum class CommitPoint : std::uint8_t {
    Sound,
    Broken
};
inline constexpr std::string_view kCommitPointBrokenEvent = "commit_point_broken";
inline constexpr std::string_view kBrokenCommitPointReason = "retired-before-retry";

enum class Phase : std::uint8_t {
    Prepare,
    Arm,
    Inspect,
    Retry
};
std::string_view PhaseName(Phase phase);
std::optional<Phase> ParsePhase(std::string_view name);

// A raw member plus the facts persisted next to it.
struct MemberImage {
    std::string bytes;
    std::uint64_t length = 0;
    std::string digest; // FNV-1a 64, 16 lower-case hex digits

    bool operator==(const MemberImage&) const = default;
};
using TreeImage = std::map<std::string, MemberImage>;

std::string DigestHex(std::string_view bytes);
// Raw regular files below root, by '/'-separated relative path. A missing root is empty.
TreeImage CaptureTree(const std::filesystem::path& root);
// Persists manifest.json (path, length, digest) and one raw file per member under directory.
bool WriteImage(const std::filesystem::path& directory, const TreeImage& image, std::string& error);
bool ReadImage(const std::filesystem::path& directory, TreeImage& image, std::string& error);

// What a member must look like at the interruption, relative to the committed tree.
enum class Expect : std::uint8_t {
    Absent, // not present
    Before, // present with the committed bytes
    Changed // present, and differing from the committed tree (or absent from it)
};

// The cut for each case. Public so a controller can document the cut it asks for.
struct CaseDefinition {
    Case id;
    bool seeded;               // a committed tree exists before the interrupted operation
    std::string_view scenario; // update, absent or create
    bool abort_operation;      // the interrupted operation is an abort, not a commit
    bool cut_during_recovery;  // a first stop leaves a journal, and recovery is then cut
    std::string_view cut_step; // snapshot step at which the process is interrupted
    bool oracle_commits;       // the oracle is the uninterrupted commit, not the rollback target
    std::string_view index_member;   // member whose completion barrier is qualified first
    std::string_view payload_member; // member that must not advance before the index
    Expect index_at_cut;
    Expect payload_at_cut;
};
const CaseDefinition& Definition(Case id);

// Everything the phases need that is not in the volume.
struct FixturePaths {
    std::filesystem::path volume; // private save root being interrupted
    std::filesystem::path trace;  // external directory: trace, images and oracle
};

using Errors = std::vector<std::string>;

// Append-only, flushed external trace (one JSON object per line). Refuses to be placed
// inside the volume it observes.
class ExternalTrace {
public:
    ExternalTrace(const std::filesystem::path& trace_directory,
                  const std::filesystem::path& volume);
    bool usable(Errors& errors) const;
    bool append(std::string_view event, std::string_view detail, Errors& errors);
    // Parsed back from disk: the events in order.
    std::vector<std::string> events() const;
    static bool Inside(const std::filesystem::path& child, const std::filesystem::path& parent);

private:
    std::filesystem::path m_file;
    bool m_outside = false;
    std::uint64_t m_sequence = 0;
};

// One phase of one case. Each phase re-reads whatever earlier phases persisted.
bool RunPhase(Case id, Phase phase, Interrupt interrupt, const FixturePaths& paths, Errors& errors);
// The same, with the commit point of the Arm phase; the other phases ignore it.
bool RunPhase(Case id,
              Phase phase,
              Interrupt interrupt,
              CommitPoint commit_point,
              const FixturePaths& paths,
              Errors& errors);

// Test seam for Interrupt::Hold. When set, a hold reports its cut step here instead of
// blocking, and the process is then treated as interrupted (every later step fails), as if
// the external controller had killed it at that cut. Null restores the blocking hold.
using HoldObserver = void (*)(std::string_view step);
void SetHoldObserverForTesting(HoldObserver observer);

// Checks used by Inspect and Retry; public so a detector can feed them forged inputs.
// Each returns an empty string when satisfied, otherwise a stable reason code.
//  - oracle-not-independent: the oracle is the volume, lies inside it, or holds a pending
//    journal (so it was recovered from, not generated).
//  - oracle-after-cut: the external trace does not show the oracle ready before the cut.
//  - index-survived-absent-case / payload-survived-absent-case: a member that must still be
//    absent (before and at the interruption) is present.
//  - retired-before-retry: the journal or its retained evidence is already gone before the
//    retry begins.
//  - precondition-index / precondition-payload: the member is not in the state the case
//    requires at its cut.
std::string CheckOracleIndependence(const std::filesystem::path& oracle_save,
                                    const std::filesystem::path& volume,
                                    const std::vector<std::string>& trace_events);
std::string CheckInterruptedPreconditions(Case id,
                                          const TreeImage& before,
                                          const TreeImage& interrupted,
                                          const TreeImage& oracle,
                                          bool recovery_pending);
// Exact comparison of the post-retry tree with the oracle (recovery artifacts excluded by
// being absent from the oracle). Empty when equal.
std::string CompareWithOracle(const TreeImage& oracle, const TreeImage& after);

} // namespace Luminumbra::Test::NativeRecovery
