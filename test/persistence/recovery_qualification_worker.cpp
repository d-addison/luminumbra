#include "persistence/CreatedWorldArtifacts.h"
#include "persistence/SaveTransaction.h"
#include "persistence/WorldSaveService.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <charconv>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra::Persistence;
using Errors = std::vector<std::string>;
constexpr auto kPlant = "chunks/region/plant-entities.json";

// Supplied by the runner's LD_PRELOAD library, whose sandbox signal probe
// intentionally runs without the observer. It is looked up at run time because
// linkers such as mold bind an undefined weak reference in an executable to
// null at link time, which would hide the preloaded hook.
using DirectorySyncFault = void (*)();
DirectorySyncFault DirectorySyncFaultHook() {
    static const auto hook = reinterpret_cast<DirectorySyncFault>(
        dlsym(RTLD_DEFAULT, "lum_pl_fail_next_directory_sync"));
    return hook;
}

std::string_view Environment(const char* key) {
    const char* value = std::getenv(key);
    if (!value)
        throw std::runtime_error(std::string("Missing worker variable ") + key);
    return value;
}

const char* OutcomeName(RecoveryOutcome outcome) {
    switch (outcome) {
        case RecoveryOutcome::NothingToDo:
            return "NothingToDo";
        case RecoveryOutcome::DiscardedStale:
            return "DiscardedStale";
        case RecoveryOutcome::RolledBack:
            return "RolledBack";
        case RecoveryOutcome::Failed:
            return "Failed";
        case RecoveryOutcome::RetainedIncomplete:
            return "RetainedIncomplete";
    }
    throw std::runtime_error("Unknown recovery outcome");
}

// These are the runner's exact diagnostic bytes. Index the real files with the
// same raw FNV digest used by SaveTransaction_test, without decoding a world.
bool FixtureDigest(const fs::path& root,
                   std::string_view name,
                   MemberDigest& out,
                   std::string& error) {
    // First indexing probes optional members too. A clean miss is an absent digest.
    if (hash_file(root / name, out.bytes, out.fnv64, out.present, nullptr))
        return true;
    error = "Cannot hash fixture member " + std::string(name);
    return false;
}

struct Injection {
    fs::path root;
    std::string_view kill;
    std::string_view fault;
    unsigned remaining;
    bool armed = false;
    std::vector<std::string> steps;

    void observe(std::string_view step, const fs::path& path) {
        // Staging, receipt relocation and payload publication also fire hooks.
        // Only count the requested index or newly created member boundary.
        if ((step == "before-replace" || step == "crash-before-restoration-completion") &&
            path != snapshot_index_path(root))
            return;
        if (step == "crash-artifact-removed" && path != root / kPlant)
            return;
        steps.emplace_back(step);
        if (step == kill && --remaining == 0)
            std::raise(SIGKILL);
        if (step != fault)
            return;
        armed = true;
        // Stop before rollback changes ownership (including an automatic retry
        // on destruction), or before cleanup moves the committed control file.
        // Both operations catch and report exceptions at these boundaries.
        if (step == "before-rollback" || step == "commit-point")
            throw std::runtime_error("Injected failure at " + std::string(step));
        DirectorySyncFaultHook()();
    }
};

Injection*& ActiveInjection() {
    static thread_local Injection* current = nullptr;
    return current;
}

struct ScopedInjection {
    explicit ScopedInjection(Injection& injection) {
        ActiveInjection() = &injection;
        set_snapshot_step_hook_for_testing(+[](const char* step, const fs::path& path) {
            ActiveInjection()->observe(step, path);
        });
    }
    ~ScopedInjection() {
        set_snapshot_step_hook_for_testing(nullptr);
        ActiveInjection() = nullptr;
    }
};

bool Publish(const fs::path& root, bool seed, std::string_view scenario, Errors& errors) {
    const bool creation = scenario.starts_with("create");
    const bool absent = !seed && scenario.starts_with("absent");
    CreatedWorldArtifacts artifacts;
    if (creation)
        artifacts.bind_existing_root(root);
    SaveTransaction transaction(
        root, seed ? 1 : 2, {}, FixtureDigest, creation ? &artifacts : nullptr);
    std::vector<std::string> names{"aether_state.efs", "world_info.json"};
    if (absent)
        names.emplace_back(kPlant);
    if (!transaction.begin(&errors) || !transaction.protect(names, &errors))
        return false;
    const auto write = [&](const char* name, const char* bytes) {
        return creation
                   ? WorldSaveService::write_file_durably(root / name, bytes, &errors, &artifacts)
                   : WorldSaveService::write_member_bytes(root, name, bytes, &errors);
    };
    if (!write("aether_state.efs", seed ? "aether-seed" : "aether-new") ||
        !write("world_info.json", seed ? "world-seed" : "world-new") ||
        (absent && !write(kPlant, "created-new")))
        return false;
    if (scenario.ends_with("_abort")) {
        transaction.abort(&errors);
        return errors.empty();
    }
    // commit can succeed with a cleanup error after the durable commit point.
    return transaction.commit(&errors) && errors.empty();
}

TEST(RecoveryQualificationWorker, Run) {
    const fs::path root = Environment("LUM_RQ_DIR");
    const fs::path result = Environment("LUM_RQ_RESULT");
    const auto mode = Environment("LUM_RQ_MODE");
    const auto scenario = Environment("LUM_RQ_SCENARIO");
    const auto kill = Environment("LUM_RQ_KILL_STEP");
    const auto fault = Environment("LUM_RQ_FAULT_STEP");
    const auto nth = Environment("LUM_RQ_KILL_NTH");
    unsigned count = 0;
    const auto parsed = std::from_chars(nth.begin(), nth.end(), count);
    ASSERT_TRUE(parsed.ec == std::errc{} && parsed.ptr == nth.end() && count > 0);
    ASSERT_TRUE(kill.empty() || fault.empty());
    ASSERT_TRUE(fault.empty() || DirectorySyncFaultHook() != nullptr);
    const auto cell = fs::current_path();
    ASSERT_TRUE(root == cell / "save" || root == cell / "powerloss/save");
    ASSERT_EQ(fs::canonical(root), root);
    ASSERT_EQ(result.parent_path(), cell);
    ASSERT_TRUE(scenario == "update" || scenario == "create" || scenario == "absent" ||
                scenario == "update_abort" || scenario == "create_abort" ||
                scenario == "absent_abort");

    Injection injection{root, kill, fault, count, false, {}};
    Errors errors;
    auto outcome = RecoveryOutcome::NothingToDo;
    bool success = false;
    try {
        const ScopedInjection hooks(injection);
        if (mode == "inspect") {
            success = true;
        } else if (mode == "recover") {
            outcome = recover_pending_journal(root, &errors);
            success = outcome != RecoveryOutcome::Failed &&
                      outcome != RecoveryOutcome::RetainedIncomplete && errors.empty();
        } else if (mode == "seed" || mode == "mutate") {
            success = Publish(root, mode == "seed", scenario, errors);
        } else {
            errors.emplace_back("Unknown worker mode");
        }
    } catch (const std::exception& error) {
        errors.emplace_back(error.what());
    }
    const nlohmann::json document{{"recovery_identity", "native-device-inode"},
                                  {"mode", mode},
                                  {"success", success},
                                  {"RecoveryOutcome", OutcomeName(outcome)},
                                  {"errors", errors},
                                  {"steps", injection.steps},
                                  {"fault_armed", injection.armed},
                                  {"journal_present", journal_pending(root)}};

    // Publish only outside the observed save. An existing result or a short
    // write must fail the phase, even if the transaction succeeded.
    const auto bytes = document.dump() + "\n";
    const int fd = ::open(result.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    const auto written = ::write(fd, bytes.data(), bytes.size());
    ASSERT_EQ(::close(fd), 0);
    ASSERT_EQ(written, static_cast<ssize_t>(bytes.size()));
    EXPECT_TRUE(success) << document.dump();
}
} // namespace
