// Lab guest for native recovery qualification. Built only with LUMINUMBRA_RECOVERY_LAB and
// never registered as a test: running it is an operator decision. It performs one fixture
// phase per invocation, so a controller can interrupt or reset the machine between phases.
//
//   native_recovery_guest --case NAME --phase prepare|arm|inspect|retry
//                         --volume DIR --trace DIR [--hold]
//
// DIR for --trace must be outside the private volume. --hold (arm only) blocks at the cut
// until the process is interrupted from outside; without it the cut is an in-process fault.
// Exit status: 0 phase satisfied, 1 phase refused (reasons on stderr), 2 usage.

#include "native_recovery_fixture.h"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace {
namespace Fixture = Luminumbra::Test::NativeRecovery;

int Usage() {
    std::fputs("usage: native_recovery_guest --case NAME --phase prepare|arm|inspect|retry "
               "--volume DIR --trace DIR [--hold]\n",
               stderr);
    return 2;
}
} // namespace

int main(int argc, char** argv) {
    std::optional<Fixture::Case> id;
    std::optional<Fixture::Phase> phase;
    Fixture::FixturePaths paths;
    auto interrupt = Fixture::Interrupt::Fault;
    for (int i = 1; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--hold") {
            interrupt = Fixture::Interrupt::Hold;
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
        else
            return Usage();
    }
    if (!id || !phase || paths.volume.empty() || paths.trace.empty())
        return Usage();
    if (interrupt == Fixture::Interrupt::Hold && *phase != Fixture::Phase::Arm)
        return Usage();
    Fixture::Errors errors;
    const bool ok = Fixture::RunPhase(*id, *phase, interrupt, paths, errors);
    for (const auto& message : errors)
        std::fprintf(stderr, "%s\n", message.c_str());
    return ok ? 0 : 1;
}
