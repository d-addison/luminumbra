#include "native_recovery_fixture.h"
#include "native_recovery_identity.h"

#include "persistence/SaveTransaction.h"

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Ordinary temporary trees and in-process fault injection only. Nothing here kills a process,
// resets a machine or touches a device; the lab guest that does is never a default test.

namespace {
namespace Fixture = Luminumbra::Test::NativeRecovery;
namespace fs = std::filesystem;

struct Sandbox {
    fs::path volume_root;
    fs::path trace_root;
    Fixture::FixturePaths paths;

    Sandbox() {
        volume_root = Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_vol_");
        trace_root = Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_trc_");
        paths.volume = volume_root / "save";
        paths.trace = trace_root / "trace";
    }
    ~Sandbox() {
        std::error_code ec;
        fs::remove_all(volume_root, ec);
        fs::remove_all(trace_root, ec);
    }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;
};

std::string Join(const Fixture::Errors& errors) {
    std::string out;
    for (const auto& message : errors)
        out += message + "; ";
    return out;
}

bool RunStep(Fixture::Case id,
             Fixture::Phase phase,
             const Sandbox& sandbox,
             Fixture::Errors& errors) {
    return Fixture::RunPhase(id, phase, Fixture::Interrupt::Fault, sandbox.paths, errors);
}

// Drives a case through prepare and arm, ready to inspect.
void Armed(Fixture::Case id, const Sandbox& sandbox) {
    Fixture::Errors errors;
    ASSERT_TRUE(RunStep(id, Fixture::Phase::Prepare, sandbox, errors)) << Join(errors);
    ASSERT_TRUE(RunStep(id, Fixture::Phase::Arm, sandbox, errors)) << Join(errors);
}

TEST(NativeRecoveryFixture, AllSixCutsHaveIndependentOracles) {
    using Fixture::Case;
    using Fixture::Phase;

    // --- Rejections first: each broken fixture must fail for its own reason. ---

    // A reused interrupted tree is not an oracle: it still carries recovery state.
    {
        Sandbox first;
        Sandbox second;
        Armed(Case::MatchingRestore, first);
        ASSERT_TRUE(Luminumbra::Persistence::journal_pending(first.paths.volume));
        const std::vector<std::string> events{"oracle_ready", "seeded"};
        EXPECT_EQ(Fixture::CheckOracleIndependence(first.paths.volume, second.paths.volume, events),
                  "oracle-not-independent");
        // Nor is the volume itself, or a directory inside it.
        EXPECT_EQ(Fixture::CheckOracleIndependence(first.paths.volume, first.paths.volume, events),
                  "oracle-not-independent");
        EXPECT_EQ(Fixture::CheckOracleIndependence(
                      first.paths.volume / "inner", first.paths.volume, events),
                  "oracle-not-independent");
        // An oracle that appears only after the cut began cannot have been generated first.
        EXPECT_EQ(Fixture::CheckOracleIndependence(second.paths.trace / "oracle",
                                                   second.paths.volume,
                                                   {"arming", "oracle_ready"}),
                  "oracle-after-cut");
        EXPECT_EQ(Fixture::CheckOracleIndependence(
                      second.paths.trace / "oracle", second.paths.volume, {"seeded"}),
                  "oracle-after-cut");
        EXPECT_TRUE(Fixture::CheckOracleIndependence(
                        second.paths.trace / "oracle", second.paths.volume, events)
                        .empty());
    }
    // An end-to-end reused tree: the interrupted image stands in for the oracle.
    {
        Sandbox sandbox;
        Fixture::Errors errors;
        Armed(Case::AbortPreviousCommit, sandbox);
        ASSERT_TRUE(RunStep(Case::AbortPreviousCommit, Phase::Inspect, sandbox, errors))
            << Join(errors);
        std::error_code ec;
        fs::remove_all(sandbox.paths.trace / "oracle" / "image", ec);
        fs::copy(sandbox.paths.trace / "interrupted",
                 sandbox.paths.trace / "oracle" / "image",
                 fs::copy_options::recursive,
                 ec);
        ASSERT_FALSE(ec);
        errors.clear();
        EXPECT_FALSE(RunStep(Case::AbortPreviousCommit, Phase::Retry, sandbox, errors));
        EXPECT_NE(Join(errors).find("differs from the oracle"), std::string::npos) << Join(errors);
    }
    // A surviving member in the absent case.
    {
        Sandbox sandbox;
        Fixture::Errors errors;
        Armed(Case::AbsentCreate, sandbox);
        ASSERT_TRUE(RunStep(Case::AbsentCreate, Phase::Inspect, sandbox, errors)) << Join(errors);
        Fixture::TreeImage before, interrupted, oracle;
        std::string error;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "before", before, error)) << error;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "interrupted", interrupted, error))
            << error;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "oracle" / "image", oracle, error))
            << error;
        const auto& definition = Fixture::Definition(Case::AbsentCreate);
        EXPECT_TRUE(Fixture::CheckInterruptedPreconditions(
                        Case::AbsentCreate, before, interrupted, oracle, true)
                        .empty());
        auto survivor = interrupted;
        survivor[std::string(definition.index_member)] = {"stale", 5, Fixture::DigestHex("stale")};
        EXPECT_EQ(Fixture::CheckInterruptedPreconditions(
                      Case::AbsentCreate, before, survivor, oracle, true),
                  "index-survived-absent-case");
        survivor = interrupted;
        survivor[std::string(definition.payload_member)] = {
            "stale", 5, Fixture::DigestHex("stale")};
        EXPECT_EQ(Fixture::CheckInterruptedPreconditions(
                      Case::AbsentCreate, before, survivor, oracle, true),
                  "payload-survived-absent-case");
        // Early retirement: recovery evidence reported gone, or its files already removed.
        EXPECT_EQ(Fixture::CheckInterruptedPreconditions(
                      Case::AbsentCreate, before, interrupted, oracle, false),
                  "retired-before-retry");
        EXPECT_EQ(Fixture::CheckInterruptedPreconditions(
                      Case::AbsentCreate, before, oracle, oracle, true),
                  "retired-before-retry");
    }
    // Early retirement end to end: recovery runs before the inspection.
    for (const auto id : {Case::MatchingRestore, Case::CleanupCommittedJournal}) {
        SCOPED_TRACE(Fixture::CaseName(id));
        Sandbox sandbox;
        Fixture::Errors errors;
        Armed(id, sandbox);
        EXPECT_NE(Luminumbra::Persistence::recover_pending_journal(sandbox.paths.volume, nullptr),
                  Luminumbra::Persistence::RecoveryOutcome::Failed);
        EXPECT_FALSE(RunStep(id, Phase::Inspect, sandbox, errors));
        EXPECT_NE(Join(errors).find("retired-before-retry"), std::string::npos) << Join(errors);
    }
    // The external trace may not sit inside the volume it observes.
    {
        Sandbox sandbox;
        sandbox.paths.trace = sandbox.paths.volume / "trace";
        Fixture::Errors errors;
        EXPECT_FALSE(RunStep(Case::MatchingRestore, Phase::Prepare, sandbox, errors));
        EXPECT_FALSE(errors.empty());
    }

    // --- All six cuts: preconditions hold, recovery is retained, and the retry matches the
    // oracle byte for byte. ---
    for (const auto id : Fixture::kAllCases) {
        SCOPED_TRACE(Fixture::CaseName(id));
        const auto& definition = Fixture::Definition(id);
        Sandbox sandbox;
        Fixture::Errors errors;
        ASSERT_TRUE(RunStep(id, Phase::Prepare, sandbox, errors)) << Join(errors);
        // The oracle is on disk, before any cut, in a directory of its own.
        Fixture::TreeImage oracle, before;
        std::string error;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "oracle" / "image", oracle, error))
            << error;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "before", before, error)) << error;
        if (!definition.oracle_commits) {
            EXPECT_EQ(Fixture::CompareWithOracle(oracle, before), "")
                << "a rollback oracle is the committed tree";
        } else {
            EXPECT_NE(Fixture::CompareWithOracle(oracle, before), "")
                << "a cleanup oracle is the new committed tree";
        }

        ASSERT_TRUE(RunStep(id, Phase::Arm, sandbox, errors)) << Join(errors);
        EXPECT_TRUE(Luminumbra::Persistence::journal_pending(sandbox.paths.volume));
        ASSERT_TRUE(RunStep(id, Phase::Inspect, sandbox, errors)) << Join(errors);

        // Every interrupted member is persisted raw, with the facts that describe it.
        Fixture::TreeImage interrupted;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "interrupted", interrupted, error))
            << error;
        EXPECT_EQ(interrupted, Fixture::CaptureTree(sandbox.paths.volume));
        for (const auto& [path, member] : interrupted) {
            EXPECT_EQ(member.length, member.bytes.size()) << path;
            EXPECT_EQ(member.digest, Fixture::DigestHex(member.bytes)) << path;
        }

        ASSERT_TRUE(RunStep(id, Phase::Retry, sandbox, errors)) << Join(errors);
        Fixture::TreeImage after;
        ASSERT_TRUE(Fixture::ReadImage(sandbox.paths.trace / "after", after, error)) << error;
        EXPECT_EQ(Fixture::CompareWithOracle(oracle, after), "");
        EXPECT_FALSE(Luminumbra::Persistence::journal_pending(sandbox.paths.volume));

        // The trace is outside the volume and shows the phases in order.
        EXPECT_FALSE(Fixture::ExternalTrace::Inside(sandbox.paths.trace, sandbox.paths.volume));
        Fixture::ExternalTrace trace(sandbox.paths.trace, sandbox.paths.volume);
        const auto events = trace.events();
        const std::vector<std::string> expected_tail{
            "prepare_started", "oracle_ready", "seeded", "arming"};
        ASSERT_GE(events.size(), 9u);
        EXPECT_TRUE(std::equal(expected_tail.begin(), expected_tail.end(), events.begin()));
        EXPECT_EQ(events.back(), "retry_complete");
    }
}

std::vector<std::string>& HeldSteps() {
    static std::vector<std::string> steps;
    return steps;
}

// Stands in for the lab controller: the hold is reported instead of blocking, and the cut
// then behaves as a dead process. No process is killed.
struct ObservedHolds {
    ObservedHolds() {
        HeldSteps().clear();
        Fixture::SetHoldObserverForTesting(
            +[](std::string_view step) { HeldSteps().emplace_back(step); });
    }
    ~ObservedHolds() {
        Fixture::SetHoldObserverForTesting(nullptr);
    }
    ObservedHolds(const ObservedHolds&) = delete;
    ObservedHolds& operator=(const ObservedHolds&) = delete;
};

TEST(NativeRecoveryFixture, LabHoldLandsOnTheCaseCut) {
    // A lab hold (process termination or VM reset) must block exactly once, at the case's
    // cut. The recovery-time cases first leave a journal through an in-process fault at
    // before-replace; holding there would make their recovery-time cut unreachable.
    for (const auto id : Fixture::kAllCases) {
        const auto& definition = Fixture::Definition(id);
        Sandbox sandbox;
        Fixture::Errors errors;
        ASSERT_TRUE(RunStep(id, Fixture::Phase::Prepare, sandbox, errors)) << Join(errors);
        const ObservedHolds observed;
        EXPECT_TRUE(Fixture::RunPhase(
            id, Fixture::Phase::Arm, Fixture::Interrupt::Hold, sandbox.paths, errors))
            << Fixture::CaseName(id) << ": " << Join(errors);
        EXPECT_EQ(HeldSteps(), std::vector<std::string>{std::string(definition.cut_step)})
            << Fixture::CaseName(id);
        // The trace shows every cut reached, the held one last.
        Fixture::ExternalTrace trace(sandbox.paths.trace, sandbox.paths.volume);
        const auto events = trace.events();
        EXPECT_EQ(std::count(events.begin(), events.end(), "cut_reached"),
                  definition.cut_during_recovery ? 2 : 1)
            << Fixture::CaseName(id);
    }
}

// The red control of the Windows cells: with the commit point broken, every case must be
// refused, whether the guest faults or holds at the cut, and never recorded as inspected.
TEST(NativeRecoveryFixture, ABrokenCommitPointIsRefusedInEveryCase) {
    for (const auto id : Fixture::kAllCases) {
        for (const auto interrupt : {Fixture::Interrupt::Fault, Fixture::Interrupt::Hold}) {
            SCOPED_TRACE(std::string(Fixture::CaseName(id)));
            const Sandbox sandbox;
            Fixture::Errors errors;
            ASSERT_TRUE(RunStep(id, Fixture::Phase::Prepare, sandbox, errors)) << Join(errors);
            {
                const ObservedHolds observed;
                ASSERT_TRUE(Fixture::RunPhase(id,
                                              Fixture::Phase::Arm,
                                              interrupt,
                                              Fixture::CommitPoint::Broken,
                                              sandbox.paths,
                                              errors))
                    << Join(errors);
            }
            EXPECT_FALSE(Luminumbra::Persistence::journal_pending(sandbox.paths.volume));
            EXPECT_FALSE(RunStep(id, Fixture::Phase::Inspect, sandbox, errors));
            EXPECT_EQ(errors, Fixture::Errors{std::string(Fixture::kBrokenCommitPointReason)});
            Fixture::TreeImage oracle;
            Fixture::TreeImage interrupted;
            std::string error;
            ASSERT_TRUE(
                Fixture::ReadImage(sandbox.paths.trace / "oracle" / "image", oracle, error));
            ASSERT_TRUE(
                Fixture::ReadImage(sandbox.paths.trace / "interrupted", interrupted, error));
            // A rollback case has really lost its committed bytes, not just its evidence.
            if (!Fixture::Definition(id).oracle_commits) {
                EXPECT_FALSE(Fixture::CompareWithOracle(oracle, interrupted).empty());
            }
            const auto events =
                Fixture::ExternalTrace(sandbox.paths.trace, sandbox.paths.volume).events();
            EXPECT_EQ(std::count(events.begin(),
                                 events.end(),
                                 std::string(Fixture::kCommitPointBrokenEvent)),
                      1);
            EXPECT_EQ(std::count(events.begin(), events.end(), std::string("inspected")), 0);
        }
    }
}

// What a lab binding pins about its guest: stable within one boot, and tied to a real volume.
TEST(NativeRecoveryFixture, GuestIdentityIsStableWithinOneBoot) {
#if defined(_WIN32)
    GTEST_SKIP() << "the Windows boot marker needs the elevated lab guest";
#else
    const Sandbox sandbox;
    std::string error;
    const auto first = Fixture::ReadGuestIdentity(sandbox.volume_root, error);
    const auto second = Fixture::ReadGuestIdentity(sandbox.volume_root, error);
    ASSERT_TRUE(first.has_value()) << error;
    ASSERT_TRUE(second.has_value()) << error;
    EXPECT_EQ(first->toolchain, "posix");
    EXPECT_EQ(first->executable_sha256.size(), 64U);
    EXPECT_FALSE(first->boot_id.empty());
    EXPECT_EQ(first->boot_id, second->boot_id);
    EXPECT_EQ(first->volume_id, second->volume_id);
    EXPECT_FALSE(Fixture::ReadGuestIdentity(sandbox.volume_root / "absent", error).has_value());
#endif
}

TEST(NativeRecoveryFixture, CaseNamesRoundTripAndPhasesParse) {
    for (const auto id : Fixture::kAllCases)
        EXPECT_EQ(Fixture::ParseCase(Fixture::CaseName(id)), id);
    EXPECT_FALSE(Fixture::ParseCase("no_such_case").has_value());
    EXPECT_EQ(Fixture::ParsePhase("inspect"), Fixture::Phase::Inspect);
    EXPECT_FALSE(Fixture::ParsePhase("reset").has_value());
}

} // namespace
