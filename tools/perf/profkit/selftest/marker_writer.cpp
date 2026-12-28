// Writes N step markers through core/StepMarker.h as fast as it can. The multi-process marker test
// starts several of these on ONE file (LUMINUMBRA_STEP_MARKERS) and checks that every line is
// whole.
//
//   marker_writer COUNT [LABEL]

#include "luminumbra_common/core/StepMarker.h"

#include <cstdint>
#include <cstdlib>

int main(int argc, char** argv) {
    const std::uint64_t count = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000;
    const char* label = argc > 2 ? argv[2] : "writer_step";
    volatile std::uint64_t sink = 0;
    for (std::uint64_t step = 1; step <= count; ++step) {
        // The index runs into large values so that lines are long, as a real long session's are.
        Luminumbra::Core::StepMarker marker(label, 900'000'000ULL + step);
        for (int i = 0; i < 200; ++i)
            sink = sink + static_cast<std::uint64_t>(i);
    }
    return 0;
}
