// A small program with known performance defects, used to prove tools/perf/profile.py finds them.
//
//   planted_slow_function   about 60 % of every ordinary step
//   planted_helper_a/b      about 25 % and 15 %
//   planted_periodic_hitch  runs only on every --hitch-every-th step and costs several steps
//
// --slowdown-percent P adds P % of the average step's work to the slow function of every step,
// which is how the self-test makes a build that is exactly P % slower in total. The program reports
// its work as counts, not times.
//
// Build (done by `profile.py selftest`):
//   g++ -O1 -g -fno-omit-frame-pointer -std=c++20 -I src planted.cpp -o planted

#include "luminumbra_common/core/StepMarker.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace planted {
volatile std::uint64_t g_sink = 0;
constexpr std::uint64_t kUnit = 20000; // loop iterations per "work unit" (about 20 microseconds)

// Each planted function holds its own loop, so the sampler attributes the time to it by name.
#define PLANTED_BODY(units)                                                                        \
    std::uint64_t x = 0x9E3779B97F4A7C15ULL ^ (units);                                             \
    for (std::uint64_t i = 0; i < (units) * kUnit; ++i) {                                          \
        x ^= x << 13;                                                                              \
        x ^= x >> 7;                                                                               \
        x ^= x << 17;                                                                              \
    }                                                                                              \
    g_sink = g_sink + x;                                                                           \
    return (units)

[[gnu::noinline]] std::uint64_t planted_slow_function(std::uint64_t units) {
    PLANTED_BODY(units);
}
[[gnu::noinline]] std::uint64_t planted_helper_a(std::uint64_t units) {
    PLANTED_BODY(units);
}
[[gnu::noinline]] std::uint64_t planted_helper_b(std::uint64_t units) {
    PLANTED_BODY(units);
}
[[gnu::noinline]] std::uint64_t planted_periodic_hitch(std::uint64_t units) {
    PLANTED_BODY(units);
}

// One ordinary step is 100 work units: 60 slow function, 25 helper a, 15 helper b.
[[gnu::noinline]] std::uint64_t RunStep(std::uint64_t index,
                                        std::uint64_t slowdown,
                                        std::uint64_t hitch_every,
                                        std::uint64_t hitch_units,
                                        bool& hitched) {
    std::uint64_t work = 0;
    work += planted_slow_function(60 + slowdown);
    work += planted_helper_a(25);
    work += planted_helper_b(15);
    hitched = hitch_every != 0 && index % hitch_every == 0;
    if (hitched)
        work += planted_periodic_hitch(hitch_units);
    return work;
}
} // namespace planted

using namespace planted;

int main(int argc, char** argv) {
    std::uint64_t steps = 300;
    std::uint64_t slowdown = 0;
    std::uint64_t hitch_every = 10;
    std::uint64_t hitch_units = 600;
    std::uint64_t sleep_us = 500;
    const char* artifact = nullptr;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string name = argv[i];
        const auto value = std::strtoull(argv[i + 1], nullptr, 10);
        if (name == "--steps")
            steps = value;
        else if (name == "--slowdown-percent")
            slowdown = value;
        else if (name == "--hitch-every")
            hitch_every = value;
        else if (name == "--hitch-units")
            hitch_units = value;
        else if (name == "--sleep-us")
            sleep_us = value;
        else if (name == "--artifact")
            artifact = argv[i + 1];
    }
    // The average step is 100 units plus the hitch spread over its period.
    const std::uint64_t average = 100 + (hitch_every ? hitch_units / hitch_every : 0);
    slowdown = slowdown * average / 100;
    std::uint64_t work = 0;
    std::uint64_t hitches = 0;
    for (std::uint64_t index = 1; index <= steps; ++index) {
        const Luminumbra::Core::StepMarker marker("planted_step", index);
        bool hitched = false;
        work += RunStep(index, slowdown, hitch_every, hitch_units, hitched);
        hitches += hitched ? 1 : 0;
        // A wait inside the step, so waiting and running are told apart.
        std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
    }
    if (artifact) {
        if (std::FILE* out = std::fopen(artifact, "w")) {
            std::fprintf(out,
                         "{\"steps\": %llu, \"work_units\": %llu, \"hitches\": %llu}\n",
                         static_cast<unsigned long long>(steps),
                         static_cast<unsigned long long>(work),
                         static_cast<unsigned long long>(hitches));
            std::fclose(out);
        }
    }
    return g_sink == 1 ? 1 : 0;
}
