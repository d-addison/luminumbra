// Lab guest for native recovery qualification, for Linux and Windows (MSVC, UCRT64) guests.
// Built only with LUMINUMBRA_RECOVERY_LAB and never registered as a test: running it is an
// operator decision. It performs one fixture phase per invocation, so a controller can
// interrupt or reset the machine between phases.
//
//   native_recovery_guest --case NAME --phase prepare|arm|inspect|retry
//                         --volume DIR --trace DIR [--hold] [--break-commit-point]
//                         [--pid-file FILE]
//   native_recovery_guest --identify --volume DIR
//
// DIR for --trace must be outside the private volume. --hold (arm only) blocks at the cut
// until the process is interrupted from outside; without it the cut is an in-process fault.
// --break-commit-point (arm only) is the red control: inspect must then refuse the volume.
// --pid-file records this process for the controller. --identify prints the toolchain, boot,
// executable digest and volume identity as one JSON line.
// Exit status: 0 phase satisfied, 1 phase refused (reasons on stderr), 2 usage.

#include "native_recovery_fixture.h"
#include "native_recovery_identity.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
namespace Fixture = Luminumbra::Test::NativeRecovery;

int Usage() {
    std::fputs("usage: native_recovery_guest --case NAME --phase prepare|arm|inspect|retry "
               "--volume DIR --trace DIR [--hold] [--break-commit-point] [--pid-file FILE]\n"
               "       native_recovery_guest --identify --volume DIR\n",
               stderr);
    return 2;
}

int Identify(const std::filesystem::path& volume) {
    std::string error;
    const auto identity = Fixture::ReadGuestIdentity(volume, error);
    if (!identity) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const nlohmann::json document{{"schema", "luminumbra.recovery_lab_guest_identity.v1"},
                                  {"toolchain", identity->toolchain},
                                  {"boot_id", identity->boot_id},
                                  {"executable_sha256", identity->executable_sha256},
                                  {"volume_id", identity->volume_id}};
    std::printf("%s\n", document.dump().c_str());
    return 0;
}

bool WritePid(const std::filesystem::path& file) {
#if defined(_WIN32)
    const auto pid = ::_getpid();
#else
    const auto pid = ::getpid();
#endif
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << pid << "\n";
    out.close();
    return out.good();
}
} // namespace

int main(int argc, char** argv) {
    std::optional<Fixture::Case> id;
    std::optional<Fixture::Phase> phase;
    Fixture::FixturePaths paths;
    auto interrupt = Fixture::Interrupt::Fault;
    auto commit_point = Fixture::CommitPoint::Sound;
    std::filesystem::path pid_file;
    bool identify = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--hold") {
            interrupt = Fixture::Interrupt::Hold;
            continue;
        }
        if (flag == "--break-commit-point") {
            commit_point = Fixture::CommitPoint::Broken;
            continue;
        }
        if (flag == "--identify") {
            identify = true;
            continue;
        }
        if (i + 1 >= argc)
            return Usage();
        const std::string_view value = argv[++i];
        if (flag == "--case")
            id = Fixture::ParseCase(value);
        else if (flag == "--phase")
            phase = Fixture::ParsePhase(value);
        else if (flag == "--volume")
            paths.volume = std::filesystem::path(std::string(value));
        else if (flag == "--trace")
            paths.trace = std::filesystem::path(std::string(value));
        else if (flag == "--pid-file")
            pid_file = std::filesystem::path(std::string(value));
        else
            return Usage();
    }
    if (identify)
        return paths.volume.empty() || id || phase ? Usage() : Identify(paths.volume);
    if (!id || !phase || paths.volume.empty() || paths.trace.empty())
        return Usage();
    if ((interrupt == Fixture::Interrupt::Hold || commit_point == Fixture::CommitPoint::Broken) &&
        *phase != Fixture::Phase::Arm)
        return Usage();
    if (!pid_file.empty() && !WritePid(pid_file)) {
        std::fputs("cannot write the pid file\n", stderr);
        return 1;
    }
    Fixture::Errors errors;
    const bool ok = Fixture::RunPhase(*id, *phase, interrupt, commit_point, paths, errors);
    for (const auto& message : errors)
        std::fprintf(stderr, "%s\n", message.c_str());
    return ok ? 0 : 1;
}
