#include "../support/UniqueTempPath.h"
#include "luminumbra_client/app/GpuPassTiming.h"
#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_client/app/RenderWorkload.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_client/rendering/FoliageCountObservation.h"
#include "luminumbra_client/rendering/UploadBudget.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
using namespace Luminumbra::Client::Measurement;

#if defined(_WIN32)
// Only the debugger smoke launches this mode. Keep the fault in the image
// whose symbols the test checks, on a second thread with a real stack.
DWORD WINAPI CrashRead(void* address) {
    return *static_cast<const volatile unsigned char*>(address);
}

int RunCrashHelper() {
    SetErrorMode(SEM_NOGPFAULTERRORBOX);
    if (!LoadLibraryW(L"opengl32.dll"))
        return 1;
    // CI stages Mesa beside the executable. Local Windows builds can use WGL.
    LoadLibraryW(L"libgallium_wgl.dll");
    HANDLE thread =
        CreateThread(nullptr, 0, CrashRead, reinterpret_cast<void*>(std::uintptr_t{1}), 0, nullptr);
    if (thread) {
        WaitForSingleObject(thread, 5000);
        CloseHandle(thread);
    }
    return 1;
}
#endif

void require(bool condition) {
    if (!condition)
        throw std::runtime_error("measurement assertion failed");
}

template<class Function>
void refuses(Function function) {
    try {
        function();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("invalid measurement input was accepted");
}

std::string fixture(const std::string& name) {
    std::ifstream input(std::string(LUMINUMBRA_SOURCE_ROOT) + "/tools/perf/fixtures/" + name,
                        std::ios::binary);
    require(input.good());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct FakeQueryState {
    std::uint32_t nextId = 0;
    std::uint64_t clock = 0;
    bool supported = true;
    bool ready = false;
    int reads = 0;
    std::map<std::uint32_t, std::uint64_t> timestamps;
};
struct FakeQueries {
    using Query = std::uint32_t;
    std::shared_ptr<FakeQueryState> state;
    bool supported() const {
        return state->supported;
    }
    void create(std::uint32_t* ids, std::size_t count) const {
        for (std::size_t i = 0; i < count; ++i)
            ids[i] = ++state->nextId;
    }
    void destroy(const std::uint32_t*, std::size_t) const {}
    void stamp(std::uint32_t id) const {
        state->timestamps[id] = (state->clock += 1000000);
    }
    bool available(std::uint32_t) const {
        return state->ready;
    }
    std::uint64_t result(std::uint32_t id) const {
        ++state->reads;
        return state->timestamps.at(id);
    }
};

void gpu_queries() {
    auto state = std::make_shared<FakeQueryState>();
    SampleRing samples(10);
    GpuQueryRing<FakeQueries> queries(samples, FakeQueries{state});
    queries.initialize();
    for (std::uint64_t frame = 400; frame < 410; ++frame) {
        samples.append(frame);
        queries.begin_frame(frame);
        queries.begin_pass(1);
        queries.end_pass(1);
        queries.end_frame();
    }
    // Eight late frames fill the ring. Reuse cannot force a read of either late frame.
    require(state->reads == 0);
    require(!samples.at(400).gpu && !samples.at(401).passSum);
    require(samples.at(400).issued[1] && !samples.at(400).passes[1]);
    state->ready = true;
    require(!samples.at(402).gpu);
    queries.drain();
    require(state->reads == 32);
    for (std::uint64_t frame = 402; frame < 410; ++frame) {
        require(samples.at(frame).frame == frame);
        require(samples.at(frame).gpu == 3.0 && samples.at(frame).passSum == 1.0);
        require(!samples.at(frame).issued[0] && !samples.at(frame).passes[0]);
    }
    queries.shutdown();
    require(state->reads == 32); // already drained; never read a frame twice

    SampleRing incomplete(1);
    GpuQueryRing<FakeQueries> missingEnd(incomplete, FakeQueries{state});
    missingEnd.initialize();
    incomplete.append(0);
    missingEnd.begin_frame(0);
    missingEnd.begin_pass(1);
    missingEnd.end_frame();
    missingEnd.drain();
    require(incomplete.at(0).gpu.has_value());
    require(!incomplete.at(0).passSum && !incomplete.at(0).passes[1]);
    missingEnd.shutdown();

    SampleRing repeated(1);
    GpuQueryRing<FakeQueries> duplicate(repeated, FakeQueries{state});
    duplicate.initialize();
    repeated.append(0);
    duplicate.begin_frame(0);
    duplicate.begin_pass(1);
    duplicate.end_pass(1);
    duplicate.begin_pass(1);
    duplicate.end_pass(1);
    duplicate.end_frame();
    duplicate.drain();
    require(repeated.at(0).gpu.has_value() && !repeated.at(0).passSum);
    duplicate.shutdown();

    SampleRing segmented(1);
    GpuQueryRing<FakeQueries> segments(segmented, FakeQueries{state});
    segments.initialize();
    segmented.append(0);
    segments.begin_frame(0);
    for (int segment = 0; segment < 600; ++segment) {
        segments.begin_pass(1);
        segments.end_pass(1);
        segments.checkpoint_passes();
    }
    segments.end_frame();
    segments.drain();
    require(segmented.at(0).issued[1] && segmented.at(0).passes[1] == 600.0);
    require(segmented.at(0).passSum == 600.0);
    segments.shutdown();

    SampleRing failedSegment(1);
    GpuQueryRing<FakeQueries> failedSegments(failedSegment, FakeQueries{state});
    failedSegments.initialize();
    failedSegment.append(0);
    failedSegments.begin_frame(0);
    failedSegments.begin_pass(1); // A partial segment remains invalid after a valid one.
    failedSegments.checkpoint_passes();
    failedSegments.begin_pass(1);
    failedSegments.end_pass(1);
    failedSegments.checkpoint_passes();
    failedSegments.end_frame();
    failedSegments.drain();
    require(failedSegment.at(0).issued[1] && !failedSegment.at(0).passes[1]);
    require(!failedSegment.at(0).passSum);
    failedSegments.shutdown();

    for (int malformed = 0; malformed < 6; ++malformed) {
        SampleRing refusedSegment(1);
        const auto firstQuery = state->nextId + 1;
        GpuQueryRing<FakeQueries> refusedSegments(refusedSegment, FakeQueries{state});
        refusedSegments.initialize();
        refusedSegment.append(0);
        refusedSegments.begin_frame(0);
        if (malformed != 0)
            refusedSegments.begin_pass(1);
        refusedSegments.end_pass(1);
        if (malformed == 1) {
            refusedSegments.begin_pass(1);
            refusedSegments.end_pass(1);
        } else if (malformed == 2) {
            state->timestamps.at(firstQuery + 5) = state->timestamps.at(firstQuery + 4) - 1;
        } else if (malformed == 3) {
            state->timestamps.at(firstQuery + 5) = state->timestamps.at(firstQuery + 4);
        } else if (malformed == 4) {
            state->timestamps.at(firstQuery + 4) = 0;
            state->timestamps.at(firstQuery + 5) = 0;
        }
        if (malformed == 5) {
            // An end followed by a begin at the same timestamp is still invalid ordering.
            refusedSegments.checkpoint_passes();
            refusedSegments.end_pass(1);
            state->timestamps.at(firstQuery + 5) = state->clock + 1000000;
            refusedSegments.begin_pass(1);
        }
        refusedSegments.checkpoint_passes();
        refusedSegments.end_frame();
        refusedSegments.drain();
        require(refusedSegment.at(0).issued[1]);
        if (malformed == 3) {
            // A checkpoint's equal nonzero pair is valid once its frame advances.
            require(refusedSegment.at(0).passes[1] == 0.0);
            require(refusedSegment.at(0).passSum == 0.0);
        } else {
            require(!refusedSegment.at(0).passes[1]);
            require(!refusedSegment.at(0).passSum);
        }
        refusedSegments.shutdown();
    }

    state->supported = false;
    SampleRing unsupported(1);
    GpuQueryRing<FakeQueries> unavailable(unsupported, FakeQueries{state});
    unavailable.initialize();
    unsupported.append(0);
    unavailable.begin_frame(0);
    unavailable.begin_pass(1);
    unavailable.end_pass(1);
    unavailable.checkpoint_passes();
    unavailable.end_frame();
    unavailable.drain();
    require(!unsupported.at(0).gpu && !unsupported.at(0).passSum);
    unavailable.shutdown();
}

void statistics() {
    std::istringstream input(fixture("distribution.txt"));
    std::size_t count = 0;
    input >> count;
    std::vector<double> values(count);
    for (double& value : values)
        input >> value;
    const auto actual = summarize(values);
    for (const double value : actual) {
        double expected = 0.0;
        input >> expected;
        require(std::abs(value - expected) < 1e-12);
    }
    require(summarize({7}) == (std::array<double, 5>{7, 7, 7, 7, 0}));
    require(percentile({0, 10, 20}, 0.95) == 19.0);
    refuses([] { summarize({}); });
    refuses([] { summarize({-1}); });
}

void traversal_deterministic() {
    std::istringstream first(fixture("surface-flight.traversal"));
    std::istringstream second(fixture("surface-flight.traversal"));
    const auto a = Traversal::read(first);
    const auto b = Traversal::read(second);
    require(a.expectedTicks == 1800 && a.duration == 60 && a.tickRate == 30);
    for (int tick = 0; tick <= a.expectedTicks; ++tick)
        require(a.sample(tick) == b.sample(tick));
    require(a.sample(0).position == (std::array<double, 3>{8, 80, 8}));
    require(a.sample(900).position == (std::array<double, 3>{248, 80, 8}));
    require(a.sample(1800).position == (std::array<double, 3>{488, 80, 8}));
    for (const int revision : {6, 7, 8, 9}) {
        auto source = fixture("surface-flight.traversal");
        source.replace(source.find("preset_revision 9"),
                       std::string("preset_revision 9").size(),
                       "preset_revision " + std::to_string(revision));
        std::istringstream historical(source);
        require(Traversal::read(historical).presetRevision == revision);
    }
    refuses([&] { a.sample(-1); });
    refuses([&] { a.sample(1801); });
}

void soak_fixtures() {
    const std::array<std::pair<const char*, int>, 2> fixtures = {
        {{"soak.traversal", 18000}, {"soak-smoke.traversal", 1800}}};
    for (const auto& [name, expectedTicks] : fixtures) {
        std::istringstream input(fixture(name));
        const auto traversal = Traversal::read(input);
        require(traversal.tickRate == 30 && traversal.speed == 100);
        require(traversal.expectedTicks == expectedTicks);
        require(traversal.expectedTicks == traversal.duration * 30);
        const auto start = traversal.sample(0).position;
        require(start == traversal.path.front().position);
        for (int tick = 0; tick <= traversal.expectedTicks; tick += 30) {
            for (const double coordinate : traversal.sample(tick).position) {
                require(std::abs(coordinate) <= 32000);
            }
        }
        const auto finish = traversal.sample(traversal.expectedTicks).position;
        for (const double coordinate : finish) {
            require(std::abs(coordinate) <= 32000);
        }
        const auto previous = traversal.sample(traversal.expectedTicks - 30).position;
        const double distance =
            std::hypot(finish[0] - previous[0], finish[1] - previous[1], finish[2] - previous[2]);
        require(std::abs(distance - 100) <= 1);
        if (expectedTicks == 18000) {
            require(traversal.expectedTicks == static_cast<int>(kMaxFrames));
            require(finish[0] - start[0] >= 20000);
        }
    }
}

void traversal_refusal() {
    const auto source = fixture("surface-flight.traversal");
    for (const auto& replacement : std::vector<std::pair<std::string, std::string>>{
             {"traversal.v1", "traversal.v2"},
             {"tick_rate 30", "tick_rate 60"},
             {"expected_ticks 1800", "expected_ticks 1799"},
             {"seed 424242", "seed -1"},
             {"preset_revision 9", "preset_revision 10"},
             {"speed_mps 8", "speed_mps 80"},
             {"cold_cache true", "cold_cache false"},
             {"point 248 80 8", "point 8 80 8"}}) {
        auto text = source;
        text.replace(text.find(replacement.first), replacement.first.size(), replacement.second);
        refuses([&] {
            std::istringstream input(text);
            Traversal::read(input);
        });
    }
    refuses([&] {
        std::istringstream input(source + "unknown 1");
        Traversal::read(input);
    });
    refuses([] {
        std::istringstream input;
        Traversal::read(input);
    });
}

void workload_definitions() {
    const std::array<const char*, 5> names = {
        "cave", "edit", "region-crossing", "save-load", "menu-entry"};
    for (const char* name : names) {
        const auto source = fixture(std::string(name) + ".traversal");
        std::istringstream first(source);
        std::istringstream second(source);
        const auto a = Traversal::read(first);
        const auto b = Traversal::read(second);
        require(a.kind != "traversal" && a.expectedTicks == 1800 && a.tickRate == 30);
        require(a.steps.size() == 1801 && a.actions.size() == b.actions.size());
        for (int tick = 0; tick <= a.expectedTicks; ++tick)
            require(a.sample(tick) == b.sample(tick));
        for (std::size_t index = 0; index < a.actions.size(); ++index) {
            require(a.actions[index].tick == b.actions[index].tick);
            require(a.actions[index].name == b.actions[index].name);
            require(a.actions[index].position == b.actions[index].position);
            require(a.actions[index].radius == b.actions[index].radius);
        }
        if (a.kind == "edit")
            for (int tick = a.actions.back().tick; tick <= a.expectedTicks; ++tick)
                require(a.sample(tick) == a.sample(a.actions.back().tick));
        refuses([&] { a.sample(a.expectedTicks + 1); });
        refuses([&] {
            std::istringstream input(source + "unknown 1");
            Traversal::read(input);
        });
    }
    {
        const auto recipe = fixture("far-edited.traversal");
        std::istringstream input(recipe);
        const auto sequence = Traversal::read(input);
        require(sequence.kind == "edit" && sequence.actions.size() == 28);
        require(sequence.commit_and_bake == 1380);
        for (const auto invalid : {"0", "1360", "1801", "1380 extra"}) {
            refuses([&] {
                std::istringstream rejected(recipe.substr(0, recipe.find("1380")) + invalid);
                Traversal::read(rejected);
            });
        }
        require(sequence.actions.front().name == "dig" && sequence.actions.back().name == "fill");
        for (const auto& [before, after] :
             std::vector<std::pair<std::string, std::string>>{{"action 280 dig", "action 0 dig"},
                                                              {"action 280 dig", "action 280 save"},
                                                              {"action 320 dig", "action 280 dig"},
                                                              {"8 16 8 5", "8 16 8 17"}}) {
            auto malformed = recipe;
            const auto offset = malformed.find(before);
            require(offset != std::string::npos);
            malformed.replace(offset, before.size(), after);
            refuses([&] {
                std::istringstream rejected(malformed);
                Traversal::read(rejected);
            });
        }
        refuses([&] {
            std::istringstream empty(recipe.substr(0, recipe.find("actions ")) + "actions 0\n");
            Traversal::read(empty);
        });
    }
    const auto source = fixture("edit.traversal");
    const std::vector<std::pair<std::string, std::string>> replacements = {
        {"workload edit", "workload unknown"},
        {"traversal.v2", "traversal.v3"},
        {"point 0", "point 1"},
        {"point 1800", "point 1799"},
        {"actions 2", "actions 65"},
        {"action 120 dig", "action 0 dig"},
        {"action 300 fill", "action 120 fill"},
        {"action 300 fill", "action 300 reload"},
        {"8 12 8 8", "8 12 8 17"},
        {"8 12 8 8", "8 12 8 -1"}};
    for (const auto& [before, after] : replacements) {
        auto text = source;
        const auto offset = text.find(before);
        require(offset != std::string::npos);
        text.replace(offset, before.size(), after);
        refuses([&] {
            std::istringstream input(text);
            Traversal::read(input);
        });
    }
}

void workload_dispatch() {
    using Event = std::pair<int, std::string>;
    const std::vector<std::pair<std::string, std::vector<Event>>> cases = {
        {"edit", {{120, "dig"}, {300, "fill"}}},
        {"save-load", {{240, "save"}, {300, "reload"}}},
        {"menu-entry",
         {{120, "menu_open"},
          {240, "settings_open"},
          {360, "settings_close"},
          {480, "menu_close"},
          {600, "main_menu"},
          {900, "enter_world"}}},
        {"region-crossing", {}}};
    for (const auto& [name, expected] : cases) {
        std::istringstream input(fixture(name + ".traversal"));
        const auto script = Traversal::read(input);
        std::size_t cursor = 0;
        std::vector<Event> executed;
        std::vector<Event> recorded;
        for (int tick = 0; tick <= script.expectedTicks; ++tick) {
            const auto event = [&](const char* operation) {
                executed.emplace_back(tick, operation);
                return ActionResult{true, 0};
            };
            require(dispatch_actions(
                script.actions,
                cursor,
                tick,
                [&](const Traversal::Action& action, bool fill) {
                    require(action.position == (std::array<double, 3>{8, 12, 8}));
                    require(action.radius == 8);
                    event(fill ? "fill" : "dig");
                    return ActionResult{true, 3};
                },
                [&](bool menu) { return event(menu ? "main_menu" : "save"); },
                [&](bool reload) { return event(reload ? "reload" : "enter_world"); },
                [&](bool open) { return event(open ? "menu_open" : "menu_close"); },
                [&](bool open) { return event(open ? "settings_open" : "settings_close"); },
                [&](const Traversal::Action& action, const ActionResult& result) {
                    require(result.succeeded);
                    require(result.modified_chunks ==
                            (action.name == "dig" || action.name == "fill" ? 3 : 0));
                    recorded.emplace_back(action.tick, action.name);
                }));
        }
        require(cursor == script.actions.size());
        require(executed == expected && recorded == expected);
    }
    // Cave preparation has multiple actions at tick zero. Preserve file order,
    // never repeat them on subsequent warmup frames at that same tick.
    std::istringstream input(fixture("cave.traversal"));
    const auto cave = Traversal::read(input);
    std::size_t cursor = 0;
    std::vector<std::array<double, 3>> positions;
    const auto edit = [&](const Traversal::Action& action, bool fill) {
        require(!fill && action.tick == 0);
        positions.push_back(action.position);
        return ActionResult{true, 1};
    };
    const auto unexpected = [](bool) -> ActionResult {
        throw std::runtime_error("unexpected cave action");
    };
    const auto record = [](const Traversal::Action&, const ActionResult&) {
    };
    require(dispatch_actions(
        cave.actions, cursor, 0, edit, unexpected, unexpected, unexpected, unexpected, record));
    require(dispatch_actions(
        cave.actions, cursor, 0, edit, unexpected, unexpected, unexpected, unexpected, record));
    require(positions.size() + 1 == cave.actions.size());
    require(cave.actions.back().tick == 120 && cave.commit_and_bake == 180);
    require(dispatch_actions(
        cave.actions,
        cursor,
        120,
        [](const Traversal::Action& action, bool fill) {
            require(!fill && action.tick == 120);
            return ActionResult{true, 1};
        },
        unexpected,
        unexpected,
        unexpected,
        unexpected,
        record));
    require(cursor == cave.actions.size());
    for (std::size_t index = 0; index < positions.size(); ++index)
        require(positions[index] == cave.actions[index].position);

    cursor = 0;
    int failures = 0;
    const auto fail = [](const Traversal::Action&, bool) {
        return ActionResult{false, 0};
    };
    require(!dispatch_actions(cave.actions,
                              cursor,
                              0,
                              fail,
                              unexpected,
                              unexpected,
                              unexpected,
                              unexpected,
                              [&](const Traversal::Action&, const ActionResult& result) {
                                  require(!result.succeeded);
                                  ++failures;
                              }));
    require(cursor == 1 && failures == 1);
}

void reload_boundaries() {
    // Cover all frame policy branches through this registered native entry.
    // Invalid nonpositive/NaN scales cannot enable the variable-dt tick path.
    const std::array<float, 6> scales{
        -1.0f, 0.0f, 0.5f, 1.0f, 16.0f, std::numeric_limits<float>::quiet_NaN()};
    for (const bool measuring : {false, true}) {
        for (const bool paused : {false, true}) {
            for (const float scale : scales) {
                require(frame_simulation_enabled(true, true, false, measuring, paused, scale) ==
                        (measuring && !paused));
                require(frame_simulation_enabled(false, true, false, measuring, paused, scale) ==
                        measuring);
                require(!frame_simulation_enabled(false, false, true, measuring, paused, scale));
                require(frame_simulation_enabled(false, false, false, measuring, paused, scale) ==
                        (scale > 0.0f));
            }
        }
    }
    require(!reload_residency_observed(0, 4));
    require(!reload_residency_observed(3, 4));
    require(reload_residency_observed(4, 4));
    require(reload_residency_observed(5, 4));
    require(!reload_residency_observed(600, 0));
    require(!reload_residency_observed(600, -1));
    require(reload_residency_observed(std::numeric_limits<std::uint64_t>::max(), 4));
    struct LoadedWorld {
        bool paused = false;
        void SetWaterBootPaused(bool on) {
            paused = on;
        }
    } world;
    {
        const ReloadWaterPause water_pause(world);
        require(world.paused);
    }
    require(!world.paused);
    refuses([&] {
        const ReloadWaterPause water_pause(world);
        require(world.paused);
        throw std::runtime_error("refused residency preparation");
    });
    require(!world.paused);
    ReloadSettlingWatchdog progressing;
    // A restream may exceed the script's 300 ticks while still doing real work.
    for (std::uint64_t pass = 1; pass <= 600; ++pass)
        require(progressing.waiting(false, {pass, 0, 0, 0}));
    require(!progressing.waiting(true, {600, 0, 0, 0}));
    require(!progressing.failed());
    for (std::size_t lane = 0; lane < 4; ++lane) {
        ReloadSettlingWatchdog stalled;
        std::array<std::uint64_t, 4> counters{};
        counters[lane] = 1;
        require(stalled.waiting(false, counters));
        for (std::size_t pass = 1; pass < ReloadSettlingWatchdog::kNoProgressPasses; ++pass) {
            // Repeated/decreasing counters are not progress; oscillation cannot
            // keep a stuck lane alive. Empty progress also expires at the bound.
            counters[lane] = pass % 2;
            require(stalled.waiting(false, counters));
        }
        require(!stalled.waiting(false, counters));
        require(stalled.failed());
        require(!stalled.waiting(false, {100, 100, 100, 100}));
        require(stalled.failed());
    }
    ReloadSettlingWatchdog empty;
    for (std::size_t pass = 1; pass < ReloadSettlingWatchdog::kNoProgressPasses; ++pass)
        require(empty.waiting(false, {}));
    require(!empty.waiting(false, {}));
    require(empty.failed());
    ReloadSettlingWatchdog immediate;
    require(!immediate.waiting(true, {}));
    require(!immediate.failed());
    using namespace std::chrono;
    ReloadInterval interval;
    const ReloadInterval::Clock::time_point origin{};
    interval.observe(9, true, origin);
    require(!interval.result());
    interval.request(10, origin);
    interval.observe(9, true, origin + milliseconds(1));
    interval.observe(10, true, origin - milliseconds(1));
    interval.observe(10, false, origin + milliseconds(2));
    require(!interval.result());
    interval.observe(11, true, origin + milliseconds(7));
    const auto first = interval.result();
    ASSERT_TRUE(first.has_value());
    if (first.has_value()) {
        const auto& checked = first.value();
        require(checked.request_frame == 10);
        require(checked.first_settled_frame == 11);
        require(checked.elapsed_ms == 7);
    }
    interval.observe(12, true, origin + milliseconds(99));
    const auto latched = interval.result();
    ASSERT_TRUE(latched.has_value());
    if (latched.has_value()) {
        const auto& checked = latched.value();
        require(checked.first_settled_frame == 11 && checked.elapsed_ms == 7);
    }
    interval.request(20, origin + milliseconds(100));
    require(!interval.result());
    interval.observe(20, true, origin + milliseconds(103));
    const auto second = interval.result();
    ASSERT_TRUE(second.has_value());
    if (second.has_value()) {
        const auto& checked = second.value();
        require(checked.request_frame == 20 && checked.first_settled_frame == 20);
        require(checked.elapsed_ms == 3);
    }

    // Save must not open the reload interval. Drive the committed script with a
    // deterministic CPU clock, including request-frame and later presents.
    ReloadInterval scripted;
    std::istringstream input(fixture("save-load.traversal"));
    const auto script = Traversal::read(input);
    std::size_t cursor = 0;
    int saves = 0;
    const auto unexpected = [](bool) -> ActionResult {
        throw std::runtime_error("unexpected save/load action");
    };
    for (int tick = 0; tick <= 304; ++tick) {
        const auto frame = static_cast<std::uint64_t>(tick) + 1;
        const auto frame_start = origin + milliseconds(tick * 10);
        require(dispatch_actions(
            script.actions,
            cursor,
            tick,
            [](const Traversal::Action&, bool) -> ActionResult {
                throw std::runtime_error("unexpected save/load edit");
            },
            [&](bool menu) {
                require(!menu && tick == 240);
                ++saves;
                return ActionResult{};
            },
            [&](bool reload) {
                require(reload && tick == 300 && saves == 1);
                scripted.request(frame, frame_start + milliseconds(3));
                return ActionResult{};
            },
            unexpected,
            unexpected,
            [](const Traversal::Action&, const ActionResult&) {}));
        scripted.observe(frame, tick < 300 || tick >= 303, frame_start + milliseconds(9));
        if (tick < 303)
            require(!scripted.result());
        else {
            const auto result = scripted.result();
            ASSERT_TRUE(result.has_value());
            if (result.has_value()) {
                const auto& checked = result.value();
                require(checked.request_frame == 301);
                require(checked.first_settled_frame == 304);
                require(checked.elapsed_ms == 36);
            }
        }
    }
    require(cursor == 2 && saves == 1);
}

TEST(RenderReloadInterval, Boundaries) {
    reload_boundaries();
}

TEST(RenderReloadInterval, ObservationAdmission) {
    EXPECT_THROW(benchmark_observation_frames(18000, 18000, 0, 0), std::invalid_argument);
    EXPECT_EQ(benchmark_observation_frames(18000, 8008, 0, 0), kMaxBudgetObservations);
    EXPECT_THROW(benchmark_observation_frames(18000, 8009, 0, 0), std::invalid_argument);
    EXPECT_EQ(benchmark_observation_frames(400, 18000, 0, 0), 28392u);
    EXPECT_EQ(benchmark_observation_frames(400, 1800, 0, 1), 15792u);
    EXPECT_EQ(benchmark_observation_frames(2200, 1800, 0, 1), 17592u);
    EXPECT_EQ(benchmark_observation_frames(400, 18000, 408, 2), kMaxBudgetObservations);
    EXPECT_THROW(benchmark_observation_frames(400, 18000, 409, 2), std::invalid_argument);
    EXPECT_THROW(benchmark_observation_frames(400, 18000, 0, 3), std::invalid_argument);
    EXPECT_EQ(benchmark_observation_frames(18000, 5000, 0, 0), 32992u);
    EXPECT_THROW(benchmark_observation_frames(18000, 5000, 0, 1), std::invalid_argument);
    EXPECT_EQ(benchmark_observation_frames(0, 1, 0, 0), 9993u);
    EXPECT_THROW(benchmark_observation_frames(18001, 1, 0, 0), std::invalid_argument);
    EXPECT_THROW(benchmark_observation_frames(1, 0, 0, 0), std::invalid_argument);
    EXPECT_THROW(benchmark_observation_frames(1, 18001, 0, 0), std::invalid_argument);
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    EXPECT_THROW(benchmark_observation_frames(1, 1, maximum, 0), std::invalid_argument);
    EXPECT_THROW(benchmark_observation_frames(1, 1, 0, maximum), std::invalid_argument);
}

TEST(RenderReloadInterval, TotalSettlingBudgetCannotBeExtendedByProgress) {
    ReloadSettlingWatchdog expired, boundary;
    for (std::size_t pass = 1; pass < kMaxReloadSettlingPasses; ++pass) {
        ASSERT_TRUE(expired.waiting(false, {pass, 0, 0, 0}));
        ASSERT_TRUE(boundary.waiting(false, {pass, 0, 0, 0}));
    }
    EXPECT_FALSE(expired.waiting(false, {kMaxReloadSettlingPasses, 0, 0, 0}));
    EXPECT_TRUE(expired.failed());
    EXPECT_FALSE(expired.waiting(true, {}));
    EXPECT_TRUE(expired.failed());
    EXPECT_FALSE(boundary.waiting(true, {}));
    EXPECT_FALSE(boundary.failed());
    EXPECT_FALSE(boundary.waiting(true, {}));
    EXPECT_TRUE(boundary.failed());
}

TEST(RenderReloadInterval, BenchmarkUploadWaitBudgetIncludesFinalFrame) {
    BenchmarkUploadWaitBudget expired, boundary, immediate;
    EXPECT_TRUE(immediate.observe(true));
    for (std::size_t frame = 1; frame < kMaxBenchmarkUploadWaitFrames; ++frame) {
        ASSERT_TRUE(expired.observe(false));
        ASSERT_TRUE(boundary.observe(false));
    }
    EXPECT_FALSE(expired.observe(false));
    EXPECT_FALSE(expired.observe(true));
    EXPECT_TRUE(boundary.observe(true));
    EXPECT_FALSE(boundary.observe(true));
}

void menu_observations() {
    struct State {
        bool in_game;
        bool paused;
        const char* visible;
    };
    const std::array<State, 7> transitions = {{{true, false, "hud"},
                                               {true, true, "pause"},
                                               {true, true, "settings"},
                                               {true, true, "pause"},
                                               {true, false, "hud"},
                                               {false, false, "main_menu"},
                                               {true, false, "hud"}}};
    for (const auto& state : transitions) {
        const auto observation =
            observe_menu(state.in_game, state.paused, [&](const char* document) {
                return std::string_view(document) == state.visible;
            });
        require(observation.state == (state.in_game ? "gameplay" : "main_menu"));
        require(observation.document == state.visible && observation.paused == state.paused);
    }
    // A queued settings request cannot manufacture a visible settings document.
    require(observe_menu(true, true, [](const char*) { return false; }).document == "none");
    require(observe_menu(false, false, [](const char*) { return true; }).document == "main_menu");
}

void foliage_observations() {
    using Luminumbra::Rendering::observe_foliage_counts;
    int reads = 0;
    const auto gpu_count = [&]() -> std::size_t {
        ++reads;
        return 17;
    };
    for (const auto& [enabled, built] :
         std::array<std::pair<bool, bool>, 3>{{{false, false}, {false, true}, {true, false}}}) {
        const auto result = observe_foliage_counts(enabled, built, true, 65536, 100, 80, gpu_count);
        require(result.instances == 0 && result.candidates == 0 && result.candidate_slots == 0);
        require(!result.gpu && reads == 0);
    }
    const auto cpu = observe_foliage_counts(true, true, false, 12, 100, 80, gpu_count);
    require(cpu.instances == 12 && cpu.candidates == 80 && cpu.candidate_slots == 100);
    require(!cpu.gpu && reads == 0);
    const auto gpu = observe_foliage_counts(true, true, true, 65536, 100, 80, gpu_count);
    require(gpu.instances == 17 && gpu.candidates == 80 && gpu.candidate_slots == 100);
    require(gpu.gpu && reads == 1);
    const auto empty = observe_foliage_counts(true, true, true, 0, 100, 0, gpu_count);
    require(empty.instances == 0 && empty.candidates == 0 && empty.candidate_slots == 100);
    require(empty.gpu && reads == 1);
    const auto rejected =
        observe_foliage_counts(true, true, true, 65536, 100, 80, []() -> std::size_t { return 0; });
    require(rejected.instances == 0 && rejected.candidates == 80 && rejected.gpu);
}

void frame_ring() {
    SampleRing ring(3);
    ring.append(400);
    ring.append(401);
    ring.append(402);
    // Deliberately resolve in reverse order to prove attribution is by issue id.
    ring.at(402).gpu = 12.0;
    ring.at(400).gpu = 10.0;
    require(!ring.at(401).gpu.has_value());
    require(ring.at(400).gpu == 10.0 && ring.at(402).gpu == 12.0);
    refuses([&] { ring.append(403); });
    refuses([&] { ring.at(399); });
    refuses([&] { ring.at(403); });
    refuses([] { const SampleRing invalid(0); });
    refuses([] { const SampleRing invalid(kMaxFrames + 1); });
}

void presentation_time() {
    using Luminumbra::Client::PresentationClock;
    PresentationClock clock;
    double wall = 7.0;
    int reads = 0;
    const auto wall_clock = [&] {
        ++reads;
        return wall;
    };
    require(clock.now(wall_clock) == 7.0 && reads == 1);
    // Simulate arbitrarily long startup and reload delays, with repeated
    // preparations/UI queries at a tick. No elapsed wall time may enter capture.
    for (const auto tick : {0u, 0u, 1u, 60u, 61u, 300u, 300u, 301u}) {
        clock.set_capture_tick(tick, 30);
        const double expected = static_cast<double>(tick) / 30.0;
        for (const double delay : {0.0, 0.25, 10.0, 600.0}) {
            wall += delay;
            require(clock.now(wall_clock) == expected);
            require(clock.capture_seconds() == expected);
        }
    }
    require(reads == 1);
    refuses([&] { clock.set_capture_tick(1, 0); });
    clock.use_wall_clock();
    require(clock.now(wall_clock) == wall && reads == 2);

    // Exercise the same per-frame selection used by the client before RmlUi
    // update and after ImGui's GLFW NewFrame. Counts are completed frames.
    using Luminumbra::Client::select_frame_presentation;
    PresentationClock selected_clock;
    std::uint64_t previous_tick = 0;
    const auto check_frame =
        [&](bool ready, std::uint32_t warmup, std::uint32_t measured, std::uint64_t expected_tick) {
            for (const double delay : {0.0, 0.25, 10.0, 600.0}) {
                wall += delay; // Startup, reload or a delayed report/screenshot frame.
                const auto frame =
                    select_frame_presentation(true, ready, warmup, measured, 60, 1800, 30);
                require(frame.tick == expected_tick);
                require(frame.imgui_delta == 1.0f / 30.0f);
                require(*frame.tick >= previous_tick);
                previous_tick = *frame.tick;
                selected_clock.set_capture_tick(*frame.tick, 30);
                require(selected_clock.now(wall_clock) ==
                        static_cast<double>(expected_tick) / 30.0);
            }
        };
    check_frame(false, 0, 0, 0); // Startup holds zero for any wall-clock delay.
    for (std::uint32_t warmup = 0; warmup < 60; ++warmup)
        check_frame(true, warmup, 0, warmup + 1);
    for (std::uint32_t measured = 0; measured < 1800; ++measured)
        check_frame(true, 60, measured, 61 + measured); // Includes paused menus and reloads.
    check_frame(true, 60, 1800, 1860);                  // Report frame.
    for (int frame = 0; frame < 4; ++frame)
        check_frame(true, 60, 1801, 1860); // Screenshot/AOV frames after the report latch.
    require(reads == 2); // Neither presentation consumer consulted the wall clock.

    // Outside v4 captures, leave both the presentation clock and GLFW delta alone.
    for (const bool ready : {false, true}) {
        const auto normal = select_frame_presentation(false, ready, 60, 1801, 60, 1800, 30);
        require(!normal.tick && !normal.imgui_delta);
    }
    refuses([] { select_frame_presentation(true, true, 0, 0, 60, 1800, 0); });
    constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
    const auto largest =
        select_frame_presentation(true, true, maximum, maximum, maximum, maximum, 30);
    require(largest.tick == 2ull * maximum);
}

void workload_world_authority() {
    // CLI startup has no capture-created id, even when metadata/seed match.
    refuses([] { require_workload_world_load(true, "existing-world", {}); });
    refuses([] { require_workload_world_load(true, {}, {}); });
    // UI and CLI share the load guard. An unrelated save stays forbidden after creation.
    refuses([] { require_workload_world_load(true, "existing-world", "capture-world"); });
    refuses([] { require_workload_world_load(true, {}, "capture-world"); });
    // Save/load and menu-entry reload only this capture's newly created world.
    require_workload_world_load(true, "capture-world", "capture-world");
    // Legacy captures and ordinary interactive loads retain their existing authority.
    require_workload_world_load(false, "existing-world", {});
    require_workload_world_load(false, "existing-world", "capture-world");
}
void pass_timing_overhead();
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2);
        const std::string name = argv[1];
#if defined(_WIN32)
        if (name == "windows-crash-helper")
            return RunCrashHelper();
#endif
        if (name == "queries")
            gpu_queries();
        else if (name == "timing-overhead")
            pass_timing_overhead();
        else if (name == "statistics")
            statistics();
        else if (name == "traversal")
            traversal_deterministic();
        else if (name == "soak") {
            soak_fixtures();
        } else if (name == "refusal")
            traversal_refusal();
        else if (name == "workloads")
            workload_definitions();
        else if (name == "dispatch")
            workload_dispatch();
        else if (name == "reload") {
            ::testing::InitGoogleTest(&argc, argv);
            return RUN_ALL_TESTS();
        } else if (name == "menus")
            menu_observations();
        else if (name == "foliage")
            foliage_observations();
        else if (name == "ring")
            frame_ring();
        else if (name == "presentation")
            presentation_time();
        else if (name == "world-authority")
            workload_world_authority();
        else
            throw std::runtime_error("unknown test");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

namespace {
struct FakeTimestampState {
    std::uint32_t next_id = 0;
    std::uint64_t clock = 0;
    bool supported = true;
    bool ready = true;
    bool frozen_clock = false;
    int calls = 0, creates = 0, stamps = 0, reads = 0, invalid_reads = 0, destroys = 0;
    // Enough bounded storage for the eight-frame benchmark ring and four-frame CSV ring.
    std::array<std::uint64_t, 1 + 8 * (2 + 2 * kAttributedPassCount)> timestamps{};
    std::array<bool, 1 + 8 * (2 + 2 * kAttributedPassCount)> unavailable{};
};

struct FakeTimestamps {
    using Query = std::uint32_t;
    std::shared_ptr<FakeTimestampState> state;
    bool supported() const {
        ++state->calls;
        return state->supported;
    }
    void create(std::uint32_t* ids, std::size_t count) const {
        ++state->calls;
        ++state->creates;
        for (std::size_t index = 0; index < count; ++index)
            ids[index] = ++state->next_id;
    }
    void destroy(const std::uint32_t*, std::size_t) const {
        ++state->calls;
        ++state->destroys;
    }
    void stamp(std::uint32_t id) const {
        ++state->calls;
        ++state->stamps;
        if (!state->frozen_clock)
            ++state->clock;
        state->timestamps.at(id) = state->clock;
    }
    bool available(std::uint32_t id) const {
        ++state->calls;
        return state->ready && !state->unavailable.at(id);
    }
    std::uint64_t result(std::uint32_t id) const {
        ++state->calls;
        ++state->reads;
        if (!state->ready || state->unavailable.at(id))
            ++state->invalid_reads;
        return state->timestamps.at(id);
    }
};

// Manual measurement only. No GL context or wall-time assertion in the unit gate.
void pass_timing_overhead() {
    using Clock = std::chrono::steady_clock;
    constexpr std::uint64_t frames = 2000;
    for (const bool enabled : {false, true}) {
        const Luminumbra::TestSupport::ScopedTempFile temp("pass_cost_", ".csv");
        auto state = std::make_shared<FakeTimestampState>();
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(enabled);
        GpuPassTimingRecorder recorder(enabled, temp.Path().parent_path() / "logs", {});
        std::vector<double> us;
        us.reserve(frames);
        GpuPassTimingFrame row;
        for (std::uint64_t frame = 1; frame <= frames; ++frame) {
            const auto start = Clock::now();
            ring.begin_presentation();
            for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
                if (gpu_pass_timing_covered(pass))
                    ring.begin_pass(pass);
                else if (enabled)
                    require(ring.begin_group(kAttributedPassNames[pass]) == pass);
                state->clock += 100000;
                ring.end_pass(pass);
            }
            ring.end_presentation(frame);
            while (ring.pop(row))
                require(recorder.record(row));
            us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
        }
        require(recorder.finish());
        require(!state->invalid_reads && (enabled || !state->calls));
        std::cout << "fake timestamps, " << frames << " frames, " << kAttributedPassCount
                  << " passes, timing " << (enabled ? "on" : "off")
                  << ", CPU us/frame p50=" << percentile(us, 0.50)
                  << " p99=" << percentile(us, 0.99) << '\n';
    }
}

// A timestamp source that reports its counter width. Results wrap modulo 2^bits unless
// wrap_results is false, which models a driver returning values wider than it advertised.
struct FakeCounterTimestamps : FakeTimestamps {
    unsigned bits = 64;
    bool wrap_results = true;
    unsigned counter_bits() const {
        return bits;
    }
    std::uint64_t result(std::uint32_t id) const {
        const auto value = FakeTimestamps::result(id);
        if (!wrap_results || bits >= 64)
            return value;
        return value & ((std::uint64_t{1} << bits) - 1);
    }
};

std::optional<double> run_counter_pair(unsigned bits,
                                       std::uint64_t begin_clock,
                                       std::uint64_t ticks,
                                       bool wrap_results = true) {
    auto state = std::make_shared<FakeTimestampState>();
    FakeCounterTimestamps backend{{state}, bits, wrap_results};
    GpuPassTimingRing<FakeCounterTimestamps> ring(backend);
    ring.initialize(true);
    ring.begin_frame(1);
    state->clock = begin_clock - 1;
    ring.begin_pass(0);
    state->clock += ticks - 1;
    ring.end_pass(0);
    ring.end_frame();
    GpuPassTimingFrame frame;
    require(ring.pop(frame));
    return frame.ms[0];
}

std::size_t timing_pass(std::string_view name) {
    const auto found = std::find(kPassNames.begin(), kPassNames.end(), name);
    if (found == kPassNames.end())
        throw std::runtime_error("unknown timing pass");
    return static_cast<std::size_t>(found - kPassNames.begin());
}

std::vector<std::string> timing_cells(const GpuPassTimingFrame& frame) {
    std::ostringstream output;
    write_gpu_pass_timing_csv_row(output, frame);
    std::istringstream input(output.str());
    std::vector<std::string> cells;
    std::string cell;
    while (std::getline(input, cell, ',')) {
        if (!cell.empty() && cell.back() == '\n')
            cell.pop_back();
        cells.push_back(cell);
    }
    return cells;
}

std::string read_timing_file(const std::filesystem::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::array<std::string, 6> timing_summary_cells(const std::string& csv, std::string_view pass) {
    std::istringstream input(csv);
    std::string row;
    while (std::getline(input, row)) {
        if (!row.starts_with(std::string(pass) + ','))
            continue;
        std::istringstream columns(row);
        std::array<std::string, 6> cells;
        for (auto& cell : cells)
            require(static_cast<bool>(std::getline(columns, cell, ',')));
        std::string extra;
        require(!std::getline(columns, extra, ','));
        return cells;
    }
    throw std::runtime_error("missing timing summary pass");
}

// A query ring backend with a configurable timestamp width. Every stamp advances the counter by
// one millisecond of ticks and wraps modulo 2^bits. WidthlessWrapQueries models a backend with
// no counter_bits() hook at all.
struct WrapQueryState {
    std::uint32_t next_id = 0;
    std::uint64_t clock = 0;
    unsigned bits = 64;
    bool raw_results = false;
    std::map<std::uint32_t, std::uint64_t> timestamps;
};
struct WrapQueriesBase {
    using Query = std::uint32_t;
    std::shared_ptr<WrapQueryState> state;
    bool supported() const {
        return true;
    }
    void create(std::uint32_t* ids, std::size_t count) const {
        for (std::size_t i = 0; i < count; ++i)
            ids[i] = ++state->next_id;
    }
    void destroy(const std::uint32_t*, std::size_t) const {}
    void stamp(std::uint32_t id) const {
        state->clock += 1000000;
        state->timestamps[id] = state->raw_results || state->bits >= 64
                                    ? state->clock
                                    : state->clock & ((std::uint64_t{1} << state->bits) - 1);
    }
    bool available(std::uint32_t) const {
        return true;
    }
    std::uint64_t result(std::uint32_t id) const {
        return state->timestamps.at(id);
    }
};
struct WrapQueries : WrapQueriesBase {
    unsigned counter_bits() const {
        return state->bits;
    }
};
using WidthlessWrapQueries = WrapQueriesBase;

// One frame with a whole-frame interval and a pass interval, then drained. The counter starts at
// `start_clock`, so a start just below the width's wrap point makes the frame cross the wrap.
template<class Queries>
SampleRing
run_query_ring_frame(unsigned bits, std::uint64_t start_clock, bool raw_results = false) {
    auto state = std::make_shared<WrapQueryState>();
    state->bits = bits;
    state->clock = start_clock;
    state->raw_results = raw_results;
    SampleRing samples(1);
    GpuQueryRing<Queries> queries(samples, Queries{{state}});
    queries.initialize();
    samples.append(7);
    queries.begin_frame(7);
    queries.begin_pass(1);
    queries.end_pass(1);
    queries.end_frame();
    queries.drain();
    queries.shutdown();
    return samples;
}
} // namespace

// These TESTs run through the existing RenderReloadInterval CTest entry, whose
// reload selector invokes RUN_ALL_TESTS without a suite filter.
TEST(GpuQueryRingAvailability, NeverReadsLateEndpointsAtCheckpointWrapOrShutdown) {
    for (const bool supported : {true, false}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->supported = supported;
        state->ready = false;
        SampleRing samples(9);
        GpuQueryRing<FakeTimestamps> ring(samples, FakeTimestamps{state});
        ring.initialize();
        for (std::uint64_t frame = 0; frame < 9; ++frame) {
            samples.append(frame);
            ring.begin_frame(frame);
            ring.begin_pass(1);
            ring.end_pass(1);
            if (frame == 1)
                ring.checkpoint_passes();
            ring.end_frame();
        }
        ring.shutdown();
        EXPECT_EQ(state->reads, 0);
        EXPECT_EQ(state->invalid_reads, 0);
        if (!supported) {
            EXPECT_EQ(state->stamps, 0);
        }
        for (std::uint64_t frame = 0; frame < 9; ++frame) {
            const auto& sample = samples.at(frame);
            EXPECT_FALSE(sample.gpu);
            EXPECT_FALSE(sample.passSum);
            EXPECT_TRUE(sample.issued[1]);
            EXPECT_FALSE(sample.passes[1]);
            EXPECT_STREQ(sample.gpu_unavailable, "unsupported_or_unresolved");
            EXPECT_STREQ(sample.pass_unavailable[1], "unsupported_or_unresolved");
        }
    }
}

TEST(GpuQueryRingAvailability, ReadyFrameDoesNotAuthorizeMissingPassEndpoint) {
    auto state = std::make_shared<FakeTimestampState>();
    SampleRing samples(1);
    GpuQueryRing<FakeTimestamps> ring(samples, FakeTimestamps{state});
    ring.initialize();
    state->unavailable.at(3) = true; // First pass begin, with a ready frame end.
    samples.append(0);
    ring.begin_frame(0);
    ring.begin_pass(0);
    ring.end_pass(0);
    ring.end_frame();
    ring.drain();
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_TRUE(samples.at(0).gpu);
    EXPECT_FALSE(samples.at(0).passes[0]);
    EXPECT_FALSE(samples.at(0).passSum);
    EXPECT_STREQ(samples.at(0).pass_unavailable[0], "unsupported_or_unresolved");
    ring.shutdown();
}

namespace {
struct DelayedFlushState {
    struct Entry {
        std::uint64_t timestamp = 0;
        std::uint64_t stamped_epoch = 0;
        int polls_after_flush = 0;
        bool issued = false;
        bool never_ready = false;
    };
    std::uint32_t next_id = 0;
    std::uint64_t clock = 1000000;
    std::uint64_t flush_epoch = 0;
    int flush_calls = 0;
    int required_polls_after_flush = 0;
    bool supported = true;
    int reads = 0;
    int invalid_reads = 0;
    std::map<std::uint32_t, Entry> entries;
    std::map<std::uint32_t, bool> pinned_unready;
};

struct DelayedFlushTimestamps {
    using Query = std::uint32_t;
    std::shared_ptr<DelayedFlushState> state;
    bool supported() const {
        return state->supported;
    }
    unsigned counter_bits() const {
        return 64u;
    }
    void create(std::uint32_t* ids, std::size_t count) const {
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t id = ++state->next_id;
            ids[i] = id;
            state->entries[id] = {};
        }
    }
    void destroy(const std::uint32_t*, std::size_t) const {}
    void stamp(std::uint32_t id) const {
        state->clock += 1000000;
        auto& entry = state->entries.at(id);
        entry.timestamp = state->clock;
        entry.stamped_epoch = state->flush_epoch;
        entry.polls_after_flush = 0;
        entry.issued = true;
        const auto pinned = state->pinned_unready.find(id);
        entry.never_ready = pinned != state->pinned_unready.end() && pinned->second;
    }
    void flush() const {
        ++state->flush_epoch;
        ++state->flush_calls;
    }
    bool available(std::uint32_t id) const {
        auto& entry = state->entries.at(id);
        if (!entry.issued || entry.never_ready)
            return false;
        if (state->flush_epoch <= entry.stamped_epoch)
            return false;
        ++entry.polls_after_flush;
        return entry.polls_after_flush > state->required_polls_after_flush;
    }
    std::uint64_t result(std::uint32_t id) const {
        ++state->reads;
        const auto& entry = state->entries.at(id);
        if (!entry.issued || entry.never_ready || state->flush_epoch <= entry.stamped_epoch ||
            entry.polls_after_flush <= state->required_polls_after_flush) {
            ++state->invalid_reads;
        }
        return entry.timestamp;
    }
};
} // namespace

TEST(GpuQueryRingAvailability, CheckpointedLateReloadPassesResolveWithoutSyntheticZero) {
    constexpr std::array<std::size_t, 5> kPasses = {0, 7, 10, 15, 18};
    auto state = std::make_shared<DelayedFlushState>();
    state->required_polls_after_flush = 1;
    SampleRing samples(1);
    GpuQueryRing<DelayedFlushTimestamps> ring(
        samples, DelayedFlushTimestamps{state}, std::chrono::milliseconds(500));
    ring.initialize();
    samples.append(0);
    ring.begin_frame(0);
    for (int segment = 0; segment < 6; ++segment) {
        for (const std::size_t pass : kPasses) {
            ring.begin_pass(pass);
            ring.end_pass(pass);
        }
        ring.checkpoint_passes();
    }
    for (const std::size_t pass : kPasses) {
        ring.begin_pass(pass);
        ring.end_pass(pass);
    }
    ring.end_frame();
    ring.drain();
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_GT(state->flush_calls, 0);
    const auto& sample = samples.at(0);
    ASSERT_TRUE(sample.gpu.has_value());
    EXPECT_EQ(sample.gpu_unavailable, nullptr);
    ASSERT_TRUE(sample.passSum.has_value());
    for (const std::size_t pass : kPasses) {
        EXPECT_TRUE(sample.issued[pass]);
        EXPECT_EQ(sample.pass_unavailable[pass], nullptr);
        EXPECT_DOUBLE_EQ(sample.passes[pass].value_or(-1.0), 7.0);
    }
    EXPECT_DOUBLE_EQ(sample.passSum.value_or(-1.0), 35.0);
    ring.shutdown();
}

TEST(GpuQueryRingAvailability, DrainFlushesAndResolvesLastFrameLatePasses) {
    constexpr std::array<std::size_t, 4> kPasses = {7, 10, 15, 18};
    auto state = std::make_shared<DelayedFlushState>();
    state->required_polls_after_flush = 2;
    SampleRing samples(1);
    GpuQueryRing<DelayedFlushTimestamps> ring(
        samples, DelayedFlushTimestamps{state}, std::chrono::milliseconds(500));
    ring.initialize();
    samples.append(0);
    ring.begin_frame(0);
    for (const std::size_t pass : kPasses) {
        ring.begin_pass(pass);
        ring.end_pass(pass);
    }
    ring.end_frame();
    ring.drain();
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_GT(state->flush_calls, 0);
    const auto& sample = samples.at(0);
    ASSERT_TRUE(sample.gpu.has_value());
    EXPECT_EQ(sample.gpu_unavailable, nullptr);
    ASSERT_TRUE(sample.passSum.has_value());
    for (const std::size_t pass : kPasses) {
        EXPECT_TRUE(sample.issued[pass]);
        EXPECT_EQ(sample.pass_unavailable[pass], nullptr);
        EXPECT_DOUBLE_EQ(sample.passes[pass].value_or(-1.0), 1.0);
    }
    EXPECT_DOUBLE_EQ(sample.passSum.value_or(-1.0), 4.0);
    ring.shutdown();
}

TEST(GpuQueryRingAvailability, PermanentlyUnresolvedPassIsExplicitlyMarkedWithReason) {
    auto state = std::make_shared<DelayedFlushState>();
    // Slot 0 pass 10 (final_blit) end query is handle 4 + 10 * 2 = 24.
    state->pinned_unready[24] = true;
    SampleRing samples(1);
    GpuQueryRing<DelayedFlushTimestamps> ring(
        samples, DelayedFlushTimestamps{state}, std::chrono::milliseconds(5));
    ring.initialize();
    samples.append(0);
    ring.begin_frame(0);
    ring.begin_pass(0);
    ring.end_pass(0);
    ring.begin_pass(10);
    ring.end_pass(10);
    ring.end_frame();
    ring.drain();
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_GT(state->flush_calls, 0);
    const auto& sample = samples.at(0);
    ASSERT_TRUE(sample.gpu.has_value());
    EXPECT_TRUE(sample.issued[0]);
    EXPECT_DOUBLE_EQ(sample.passes[0].value_or(-1.0), 1.0);
    EXPECT_EQ(sample.pass_unavailable[0], nullptr);
    EXPECT_TRUE(sample.issued[10]);
    EXPECT_FALSE(sample.passes[10].has_value());
    EXPECT_STREQ(sample.pass_unavailable[10], "unsupported_or_unresolved");
    EXPECT_FALSE(sample.passSum.has_value());
    ring.shutdown();
}

TEST(GpuQueryRingAvailability, UnsupportedDriverExplicitlyReportsReasonForEveryIssuedPass) {
    constexpr std::array<std::size_t, 4> kPasses = {7, 10, 15, 18};
    auto state = std::make_shared<DelayedFlushState>();
    state->supported = false;
    SampleRing samples(1);
    GpuQueryRing<DelayedFlushTimestamps> ring(
        samples, DelayedFlushTimestamps{state}, std::chrono::milliseconds(5));
    ring.initialize();
    samples.append(0);
    ring.begin_frame(0);
    for (const std::size_t pass : kPasses) {
        ring.begin_pass(pass);
        ring.end_pass(pass);
    }
    ring.checkpoint_passes();
    for (const std::size_t pass : kPasses) {
        ring.begin_pass(pass);
        ring.end_pass(pass);
    }
    ring.end_frame();
    ring.drain();
    EXPECT_EQ(state->reads, 0);
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_EQ(state->flush_calls, 0);
    const auto& sample = samples.at(0);
    EXPECT_FALSE(sample.gpu.has_value());
    EXPECT_STREQ(sample.gpu_unavailable, "unsupported_or_unresolved");
    EXPECT_FALSE(sample.passSum.has_value());
    for (const std::size_t pass : kPasses) {
        EXPECT_TRUE(sample.issued[pass]);
        EXPECT_FALSE(sample.passes[pass].has_value());
        EXPECT_STREQ(sample.pass_unavailable[pass], "unsupported_or_unresolved");
    }
    ring.shutdown();
}

TEST(GpuPassTiming, CachedPresentationHasOneNotRunRow) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_presentation();
    GpuPassTimingFrame frame;
    EXPECT_FALSE(ring.pop(frame));
    ring.end_presentation();
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 1u);
    EXPECT_EQ(frame.status, GpuPassTimingStatus::Ok);
    const auto cells = timing_cells(frame);
    for (std::size_t pass = 0; pass < kPassCount; ++pass) {
        EXPECT_FALSE(frame.issued[pass]);
        EXPECT_EQ(cells[3 + pass], gpu_pass_timing_covered(pass) ? "not_run" : "not_instrumented");
    }
    EXPECT_FALSE(ring.pop(frame));
}

TEST(GpuPassTiming, TwoRenderCallsFoldIntoOnePresentation) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    for (int render = 0; render < 2; ++render) {
        ring.begin_presentation(); // Nested entry must preserve the current slot.
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.begin_pass(static_cast<std::size_t>(render + 1));
        ring.end_pass(static_cast<std::size_t>(render + 1));
    }
    GpuPassTimingFrame frame;
    EXPECT_FALSE(ring.pop(frame));
    ring.end_presentation();
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 1u);
    EXPECT_TRUE(frame.issued[0]);
    EXPECT_EQ(timing_cells(frame)[3], "unavailable"); // Repeated pair is not a duration.
    EXPECT_TRUE(frame.ms[1].has_value());
    EXPECT_TRUE(frame.ms[2].has_value());
    EXPECT_EQ(timing_cells(frame)[6], "not_run");
    EXPECT_FALSE(ring.pop(frame));
}

TEST(GpuPassTiming, DiscardPresentationReusesLabelWithoutPublishingOrFoldingPasses) {
    for (const bool supported : {false, true}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->supported = supported;
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.discard_presentation(); // Disabled is a no-op, including backend calls.
        EXPECT_EQ(state->calls, 0);
        ring.initialize(true);
        ring.discard_presentation(); // Nothing open.
        ring.begin_presentation();
        ring.begin_pass(0);
        ring.end_pass(0);
        const auto calls_before_discard = state->calls;
        ring.discard_presentation();
        ring.discard_presentation();
        EXPECT_EQ(state->calls, calls_before_discard);
        GpuPassTimingFrame frame;
        EXPECT_FALSE(ring.pop(frame));
        ring.begin_pass(2); // Discard also detaches the active slot.
        ring.end_pass(2);
        ring.begin_presentation();
        ring.begin_pass(1);
        ring.end_pass(1);
        ring.end_presentation();
        ring.discard_presentation(); // An ended presentation cannot be discarded.
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, 1u);
        EXPECT_EQ(frame.sequence, 0u);
        EXPECT_EQ(frame.status,
                  supported ? GpuPassTimingStatus::Ok : GpuPassTimingStatus::Unsupported);
        EXPECT_FALSE(frame.issued[0]);
        EXPECT_FALSE(frame.issued[2]);
        EXPECT_TRUE(frame.issued[1]); // CPU attribution survives unsupported queries.
        if (supported) {
            EXPECT_TRUE(frame.ms[1].has_value());
        }
        EXPECT_FALSE(ring.pop(frame));
        ring.begin_presentation();
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.discard_presentation();
        ring.finish_presentations();
        EXPECT_FALSE(ring.pop(frame));
        EXPECT_EQ(state->invalid_reads, 0);
    }
}

TEST(GpuPassTiming, DiscardPreservesPendingSequenceAcrossRingReuse) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    std::uint64_t rows = 0;
    const auto drain = [&] {
        GpuPassTimingFrame frame;
        while (ring.pop(frame)) {
            EXPECT_EQ(frame.sequence, rows);
            EXPECT_EQ(frame.frame, ++rows);
            EXPECT_EQ(frame.status, GpuPassTimingStatus::Dropped);
            EXPECT_FALSE(frame.issued[0]);
            EXPECT_TRUE(frame.issued[1]);
        }
    };
    constexpr std::uint64_t presentations = 3 * kGpuPassTimingFrameRing;
    for (std::uint64_t index = 0; index < presentations; ++index) {
        ring.begin_presentation();
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.discard_presentation();
        ring.discard_presentation();
        drain(); // Acquiring a full ring slot may already have dropped its oldest row.
        ring.begin_presentation();
        ring.begin_pass(1);
        ring.end_pass(1);
        ring.end_presentation();
        ring.discard_presentation();
        drain();
        EXPECT_EQ(state->reads, 0);
        EXPECT_EQ(state->invalid_reads, 0);
    }
    EXPECT_EQ(rows, presentations - kGpuPassTimingFrameRing);
    // Discard in a full ring still preserves the drop performed when acquiring its slot.
    ring.begin_presentation();
    ring.discard_presentation();
    drain();
    EXPECT_EQ(rows, presentations - kGpuPassTimingFrameRing + 1);
    ring.finish_presentations();
    drain();
    EXPECT_EQ(rows, presentations);
    EXPECT_EQ(ring.dropped_frames(), presentations);
    EXPECT_EQ(ring.lost_results(), 0u);
    EXPECT_EQ(state->reads, 0);
    EXPECT_EQ(state->invalid_reads, 0);
    // Resume after flushing: the discarded sequence must still be available.
    state->ready = true;
    ring.begin_presentation();
    ring.begin_pass(2);
    ring.end_pass(2);
    ring.end_presentation();
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.sequence, presentations);
    EXPECT_EQ(frame.frame, presentations + 1);
    EXPECT_EQ(frame.status, GpuPassTimingStatus::Ok);
    EXPECT_FALSE(frame.issued[0]);
    EXPECT_FALSE(frame.issued[1]);
    EXPECT_TRUE(frame.ms[2].has_value());
    EXPECT_FALSE(ring.pop(frame));
}

TEST(GpuPassTiming, DiscardAllowsPendingRowsToCompleteInOrder) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_presentation();
    ring.begin_pass(1);
    ring.end_pass(1);
    ring.end_presentation();
    ring.begin_presentation();
    ring.begin_pass(0);
    ring.end_pass(0);
    ring.discard_presentation();
    GpuPassTimingFrame frame;
    EXPECT_FALSE(ring.pop(frame));
    EXPECT_EQ(state->reads, 0);
    EXPECT_EQ(state->invalid_reads, 0);
    state->ready = true;
    ring.begin_presentation();
    ring.begin_pass(2);
    ring.end_pass(2);
    ring.end_presentation();
    for (std::uint64_t sequence = 0; sequence < 2; ++sequence) {
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.sequence, sequence);
        EXPECT_EQ(frame.frame, sequence + 1);
        EXPECT_EQ(frame.status, GpuPassTimingStatus::Ok);
        EXPECT_FALSE(frame.issued[0]);
        EXPECT_TRUE(frame.ms[static_cast<std::size_t>(sequence + 1)].has_value());
    }
    EXPECT_FALSE(ring.pop(frame));
    EXPECT_EQ(state->invalid_reads, 0);
}

TEST(GpuPassTiming, FailedCaptureFoldsIntoNextPresentationUnlessDiscarded) {
    for (const bool discard : {false, true}) {
        auto state = std::make_shared<FakeTimestampState>();
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(true);
        ring.begin_presentation();
        ring.begin_pass(0);
        ring.end_pass(0);
        // Without discard, re-entering preserves the failed capture's open slot.
        if (discard) {
            ring.discard_presentation();
        }
        ring.begin_presentation();
        ring.begin_pass(1);
        ring.end_pass(1);
        ring.end_presentation();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, 1u);
        EXPECT_EQ(frame.sequence, 0u);
        EXPECT_EQ(frame.issued[0], !discard);
        EXPECT_EQ(frame.ms[0].has_value(), !discard);
        EXPECT_TRUE(frame.ms[1].has_value());
        EXPECT_FALSE(ring.pop(frame));
    }
}

TEST(GpuPassTiming, UploadSettlingEarlyReturnStillPresentsOneRow) {
    using Luminumbra::Rendering::draw_upload_frame;
    using Luminumbra::Rendering::UploadPresentation;
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    std::uint64_t presentations = 0;
    for (const auto policy : {UploadPresentation::Settled, UploadPresentation::Loading}) {
        ring.begin_presentation();
        const auto render = [&] {
            if (!draw_upload_frame(policy, false))
                return;
            ring.begin_pass(0);
            ring.end_pass(0);
        };
        render();
        ring.end_presentation();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, ++presentations);
        EXPECT_EQ(timing_cells(frame)[3], "not_run");
        EXPECT_FALSE(ring.pop(frame));
    }
}

TEST(GpuPassTiming, MixedSequenceHasExactlyOneRowPerPresentation) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    constexpr std::array<int, 8> render_counts{0, 1, 2, 0, 3, 1, 0, 2};
    std::uint64_t presentations = 0;
    for (const int renders : render_counts) {
        ring.begin_presentation();
        for (int render = 0; render < renders; ++render) {
            ring.begin_presentation();
            ring.begin_pass(0);
            ring.end_pass(0);
        }
        ring.end_presentation();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, ++presentations);
        EXPECT_EQ(frame.sequence, presentations - 1);
        EXPECT_EQ(frame.issued[0], renders != 0);
        EXPECT_FALSE(ring.pop(frame));
    }
    ring.finish_presentations();
    GpuPassTimingFrame frame;
    EXPECT_FALSE(ring.pop(frame));
    EXPECT_EQ(presentations, render_counts.size());
}

TEST(GpuPassTiming, PresentationFailureAndExitNeverInventRowsOrWait) {
    for (const bool supported : {false, true}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->supported = supported;
        state->ready = false;
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(true);
        ring.begin_presentation();
        ring.begin_presentation(); // A capture retry/failure retains this presentation.
        GpuPassTimingFrame frame;
        EXPECT_FALSE(ring.pop(frame));
        ring.end_presentation();
        ring.begin_presentation(); // Aborted before swap; must not become a row on exit.
        ring.finish_presentations();
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, 1u);
        EXPECT_EQ(frame.status,
                  supported ? GpuPassTimingStatus::Dropped : GpuPassTimingStatus::Unsupported);
        EXPECT_FALSE(ring.pop(frame));
        ring.finish_presentations();
        EXPECT_FALSE(ring.pop(frame));
        EXPECT_EQ(state->invalid_reads, 0);
        EXPECT_EQ(state->reads, 0);
    }
}

TEST(GpuPassTiming, DelayedMixedPresentationsRetainEveryRowThroughExit) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    std::uint64_t rows = 0;
    const auto drain = [&] {
        GpuPassTimingFrame frame;
        while (ring.pop(frame)) {
            EXPECT_EQ(frame.frame, ++rows);
            EXPECT_EQ(frame.status, GpuPassTimingStatus::Dropped);
        }
    };
    // More presentations than the query ring and result FIFO; draining each swap is bounded.
    constexpr std::uint64_t presentations = 24;
    for (std::uint64_t present = 0; present < presentations; ++present) {
        ring.begin_presentation();
        if (present % 2 != 0) {
            ring.begin_pass(0);
            ring.end_pass(0);
        }
        ring.end_presentation();
        drain();
    }
    ring.finish_presentations();
    drain();
    EXPECT_EQ(rows, presentations);
    EXPECT_EQ(ring.dropped_frames(), presentations);
    EXPECT_EQ(ring.lost_results(), 0u);
    EXPECT_EQ(state->invalid_reads, 0);
}

TEST(GpuPassTiming, CachedPresentAfterNestedSwapAndDisabledPresentAreSafe) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.begin_presentation();
    ring.end_presentation();
    ring.finish_presentations();
    EXPECT_EQ(state->calls, 0);
    ring.initialize(true);
    ring.begin_presentation();
    ring.begin_pass(0);
    ring.end_pass(0);
    ring.end_presentation(); // Nested capture consumes the open presentation.
    ring.end_presentation(); // Outer swap reuses the last image without any render.
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 1u);
    EXPECT_TRUE(frame.ms[0].has_value());
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 2u);
    EXPECT_EQ(timing_cells(frame)[3], "not_run");
    EXPECT_FALSE(ring.pop(frame));
}

TEST(GpuPassTiming, RingNeverBlocksOnUnavailableResults) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    constexpr std::size_t frames = 4 * kGpuPassTimingFrameRing;
    for (std::size_t index = 0; index < frames; ++index) {
        ring.begin_frame(100 + index);
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.end_frame();
    }
    EXPECT_EQ(state->reads, 0);
    EXPECT_EQ(ring.dropped_frames(), frames - kGpuPassTimingFrameRing);
    GpuPassTimingFrame frame;
    std::size_t dropped = 0;
    while (ring.pop(frame)) {
        EXPECT_EQ(frame.status, GpuPassTimingStatus::Dropped);
        EXPECT_EQ(frame.frame, 100 + dropped);
        EXPECT_EQ(frame.sequence, dropped);
        EXPECT_TRUE(frame.issued[0]);
        for (const auto& value : frame.ms)
            EXPECT_FALSE(value.has_value());
        ++dropped;
    }
    EXPECT_EQ(dropped, ring.dropped_frames());
    EXPECT_EQ(state->invalid_reads, 0);
}

TEST(GpuPassTiming, NotReadySamplesReportUnavailableNeverZero) {
    // Exercise missing begin and missing end availability independently.
    for (const std::size_t unavailable_query : {std::size_t{2}, std::size_t{3}}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->unavailable[unavailable_query] = true;
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(true);
        ring.begin_frame(91);
        ring.begin_pass(0);
        state->clock += 1999999;
        ring.end_pass(0);
        ring.begin_pass(1);
        state->clock += 2999999;
        ring.end_pass(1);
        ring.end_frame();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.status, GpuPassTimingStatus::Ok);
        EXPECT_FALSE(frame.ms[0].has_value());
        ASSERT_TRUE(frame.ms[1].has_value());
        const double milliseconds = frame.ms[1].value_or(-1.0);
        EXPECT_DOUBLE_EQ(milliseconds, 3.0);
        const auto cells = timing_cells(frame);
        EXPECT_EQ(cells[3], "unavailable");
        EXPECT_NE(cells[3], "0.0000");
        EXPECT_EQ(cells[4], "3.0000");
        EXPECT_EQ(state->reads, 4); // Two pass endpoints plus the independent frame pair.
        EXPECT_EQ(state->invalid_reads, 0);
    }
}

TEST(GpuPassTiming, TimestampPairClassification) {
    EXPECT_FALSE(gpu_timestamp_pair_ms(9, 9).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(9, 8).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(0, 0).has_value());
    const auto duration = gpu_timestamp_pair_ms(7, 1500007);
    ASSERT_TRUE(duration.has_value());
    EXPECT_DOUBLE_EQ(duration.value_or(-1.0), 1.5);
}

TEST(GpuPassTiming, WidthAwarePairsSurviveCounterWrap) {
    constexpr std::uint64_t kMask30 = (std::uint64_t{1} << 30) - 1;
    constexpr std::uint64_t kMask32 = (std::uint64_t{1} << 32) - 1;
    // 1.5 ms of ticks across the wrap point.
    const auto wrapped30 = gpu_timestamp_pair_ms(kMask30 - 1000000, 499999, 30);
    ASSERT_TRUE(wrapped30.has_value());
    EXPECT_DOUBLE_EQ(wrapped30.value_or(-1.0), 1.5);
    const auto wrapped32 = gpu_timestamp_pair_ms(kMask32 - 1000000, 499999, 32);
    ASSERT_TRUE(wrapped32.has_value());
    EXPECT_DOUBLE_EQ(wrapped32.value_or(-1.0), 1.5);
    // A 64-bit counter never wraps in practice: a reversed pair is a driver fault, not a wrap.
    EXPECT_FALSE(
        gpu_timestamp_pair_ms(~std::uint64_t{0} - 1000000, std::uint64_t{499999}, 64).has_value());
    // The narrowest pair: one tick across the wrap.
    const auto narrow = gpu_timestamp_pair_ms(kMask30, 0, 30);
    ASSERT_TRUE(narrow.has_value());
    EXPECT_DOUBLE_EQ(narrow.value_or(-1.0), 1e-6);
    const auto one_bit = gpu_timestamp_pair_ms(1, 0, 1);
    ASSERT_TRUE(one_bit.has_value());
    EXPECT_DOUBLE_EQ(one_bit.value_or(-1.0), 1e-6);
}

TEST(GpuPassTiming, WidthAwarePairsKeepNonWrappingBehavior) {
    for (const unsigned bits : {30u, 32u, 48u, 64u}) {
        const auto duration = gpu_timestamp_pair_ms(7, 1500007, bits);
        ASSERT_TRUE(duration.has_value()) << bits;
        EXPECT_DOUBLE_EQ(duration.value_or(-1.0), 1.5) << bits;
        EXPECT_FALSE(gpu_timestamp_pair_ms(9, 9, bits).has_value()) << bits;
        EXPECT_FALSE(gpu_timestamp_pair_ms(0, 0, bits).has_value()) << bits;
    }
    // Without a reported width, a reversed pair is still never treated as a wrap.
    EXPECT_FALSE(gpu_timestamp_pair_ms(9, 8).has_value());
    // A pair at the top of the representable range does not overflow.
    const auto top = gpu_timestamp_pair_ms(0, (std::uint64_t{1} << 30) - 1, 30);
    ASSERT_TRUE(top.has_value());
    EXPECT_DOUBLE_EQ(top.value_or(-1.0), static_cast<double>((1u << 30) - 1) / 1e6);
}

TEST(GpuPassTiming, WidthAwarePairsRejectOutOfWidthTimestampsAndInvalidWidths) {
    const std::uint64_t over30 = std::uint64_t{1} << 30;
    EXPECT_FALSE(gpu_timestamp_pair_ms(over30, 5, 30).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(5, over30, 30).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(5, over30 + 10, 30).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(0, std::uint64_t{1} << 32, 32).has_value());
    EXPECT_FALSE(gpu_timestamp_pair_ms(2, 3, 1).has_value());
    for (const unsigned bits : {0u, 65u, 128u, ~0u}) {
        EXPECT_FALSE(gpu_timestamp_pair_ms(1, 1500001, bits).has_value()) << bits;
        EXPECT_FALSE(gpu_timestamp_pair_ms(1500001, 1, bits).has_value()) << bits;
    }
}

TEST(GpuPassTiming, RingReportsPairsAcrossCounterWrap) {
    constexpr std::uint64_t kMask30 = (std::uint64_t{1} << 30) - 1;
    constexpr std::uint64_t kMask32 = (std::uint64_t{1} << 32) - 1;
    const auto wrapped30 = run_counter_pair(30, kMask30 - 1000000, 1500000);
    ASSERT_TRUE(wrapped30.has_value());
    EXPECT_DOUBLE_EQ(wrapped30.value_or(-1.0), 1.5);
    const auto wrapped32 = run_counter_pair(32, kMask32 - 1000000, 1500000);
    ASSERT_TRUE(wrapped32.has_value());
    EXPECT_DOUBLE_EQ(wrapped32.value_or(-1.0), 1.5);
    EXPECT_FALSE(run_counter_pair(64, ~std::uint64_t{0} - 1000000, 1500000).has_value());
    // Without a wrap the result is the same as before.
    const auto plain = run_counter_pair(30, 100, 1500000);
    ASSERT_TRUE(plain.has_value());
    EXPECT_DOUBLE_EQ(plain.value_or(-1.0), 1.5);
}

TEST(GpuPassTiming, RingRejectsOutOfWidthResultsAndInvalidWidths) {
    constexpr std::uint64_t kMask30 = (std::uint64_t{1} << 30) - 1;
    // A driver returning values wider than the advertised counter is not trusted.
    EXPECT_FALSE(run_counter_pair(30, kMask30 - 1000000, 1500000, false).has_value());
    EXPECT_FALSE(run_counter_pair(0, 100, 1500000).has_value());
    EXPECT_FALSE(run_counter_pair(65, 100, 1500000).has_value());
}

TEST(GpuPassTiming, NonAdvancingTimestampsReportUnavailableNeverZero) {
    for (const std::uint64_t clock : {std::uint64_t{0}, std::uint64_t{42}}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->clock = clock;
        state->frozen_clock = true;
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(true);
        ring.begin_frame(1);
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.end_frame();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_TRUE(frame.issued[0]);
        EXPECT_FALSE(frame.ms[0].has_value());
        EXPECT_EQ(timing_cells(frame)[3], "unavailable");
        EXPECT_NE(timing_cells(frame)[3], "0.0000");
    }
}

// The benchmark detector also checks checkpointed segments before frame completion.
TEST(GpuPassTiming, AdvancingFramePublishesEqualPassAndNonNullSum) {
    for (const bool checkpoint : {false, true}) {
        for (const unsigned bits : {30u, 32u, 64u}) {
            auto state = std::make_shared<FakeTimestampState>();
            state->clock = (std::uint64_t{1} << 30) - 3;
            SampleRing samples(1);
            GpuQueryRing<FakeCounterTimestamps> ring(samples,
                                                     FakeCounterTimestamps{{state}, bits, true});
            ring.initialize();
            samples.append(7);
            ring.begin_frame(7);
            state->frozen_clock = true;
            ring.begin_pass(1);
            ring.end_pass(1);
            if (checkpoint)
                ring.checkpoint_passes();
            // Cross a narrow counter wrap; proof belongs to this frame, not another pass.
            state->clock += 10;
            state->frozen_clock = false;
            ring.end_frame();
            ring.drain();
            const auto& sample = samples.at(7);
            ASSERT_TRUE(sample.gpu.has_value());
            EXPECT_GT(sample.gpu.value_or(-1.0), 0.0);
            ASSERT_TRUE(sample.passes[1].has_value());
            EXPECT_DOUBLE_EQ(sample.passes[1].value_or(-1.0), 0.0);
            ASSERT_TRUE(sample.passSum.has_value());
            EXPECT_DOUBLE_EQ(sample.passSum.value_or(-1.0), 0.0);
            ring.shutdown();
        }
    }
}

TEST(GpuPassTiming, FrozenFrameKeepsEqualPassAndSumUnavailable) {
    for (const bool checkpoint : {false, true}) {
        for (const std::uint64_t clock : {std::uint64_t{0}, std::uint64_t{42}}) {
            auto state = std::make_shared<FakeTimestampState>();
            state->clock = clock;
            state->frozen_clock = true;
            SampleRing samples(1);
            GpuQueryRing<FakeTimestamps> ring(samples, FakeTimestamps{state});
            ring.initialize();
            samples.append(0);
            ring.begin_frame(0);
            ring.begin_pass(1);
            ring.end_pass(1);
            if (checkpoint)
                ring.checkpoint_passes();
            ring.end_frame();
            ring.drain();
            EXPECT_FALSE(samples.at(0).gpu.has_value());
            EXPECT_FALSE(samples.at(0).passes[1].has_value());
            EXPECT_FALSE(samples.at(0).passSum.has_value());
            ring.shutdown();
        }
    }
}

TEST(GpuPassTiming, EqualCsvPassRequiresReadableAdvancingFrame) {
    for (const unsigned bits : {0u, 30u, 64u, 65u}) {
        // Unknown/invalid width, zero endpoints, reversed frame, out-of-width endpoints,
        // and unreadable frame proof must never authorize a zero pass sample.
        for (int failure = 0; failure < 7; ++failure) {
            auto state = std::make_shared<FakeTimestampState>();
            state->clock = 42;
            GpuPassTimingRing<FakeCounterTimestamps> ring(
                FakeCounterTimestamps{{state}, bits, false});
            ring.initialize(true);
            ring.begin_frame(1);
            state->frozen_clock = true;
            if (failure == 1)
                state->clock = 0;
            else if (failure == 2)
                state->clock = std::uint64_t{1} << 63;
            ring.begin_pass(0);
            ring.end_pass(0);
            if (failure == 3)
                state->clock = 1; // Reversed at 64 bits; wrap remains legitimate at narrow widths.
            else if (failure != 4)
                state->clock = 50;
            if (failure == 5)
                state->unavailable[2 + 2 * kAttributedPassCount] = true;
            if (failure == 6)
                state->unavailable[1] = true; // End sentinel not ready: retain pending frame.
            ring.end_frame();
            GpuPassTimingFrame frame;
            if (failure == 6) {
                EXPECT_FALSE(ring.pop(frame));
                EXPECT_EQ(state->reads, 0);
                ring.finish_presentations();
                ASSERT_TRUE(ring.pop(frame));
                EXPECT_EQ(frame.status, GpuPassTimingStatus::Dropped);
            } else {
                ASSERT_TRUE(ring.pop(frame));
                const bool valid =
                    (bits == 30 || bits == 64) &&
                    (failure == 0 || (failure == 2 && bits == 64) || (failure == 3 && bits == 30));
                EXPECT_EQ(frame.ms[0].has_value(), valid);
                if (valid) {
                    EXPECT_DOUBLE_EQ(frame.ms[0].value_or(-1.0), 0.0);
                }
            }
            EXPECT_EQ(state->invalid_reads, 0);
        }
    }
}

TEST(GpuPassTiming, AdvancingFrameKeepsZeroPairsUnavailableAndPublishesOtherPasses) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_frame(1);
    state->frozen_clock = true;
    state->clock = 0;
    ring.begin_pass(0);
    ring.end_pass(0);
    state->clock = 42;
    ring.begin_pass(1);
    ring.end_pass(1);
    state->frozen_clock = false;
    ring.begin_pass(2);
    state->clock += 1499999;
    ring.end_pass(2);
    ring.end_frame();
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_FALSE(frame.ms[0].has_value());
    ASSERT_TRUE(frame.ms[1].has_value());
    EXPECT_DOUBLE_EQ(frame.ms[1].value_or(-1.0), 0.0);
    ASSERT_TRUE(frame.ms[2].has_value());
    EXPECT_DOUBLE_EQ(frame.ms[2].value_or(-1.0), 1.5);
    const auto cells = timing_cells(frame);
    EXPECT_EQ(cells[3], "unavailable");
    EXPECT_EQ(cells[4], "0.0000");
    EXPECT_EQ(cells[5], "1.5000");
}

TEST(GpuPassTiming, NonAdvancingSummaryCountsUnavailableWithoutPercentiles) {
    auto state = std::make_shared<FakeTimestampState>();
    state->frozen_clock = true;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    GpuPassTimingSummary summary;
    for (const std::uint64_t label : {std::uint64_t{0}, std::uint64_t{42}}) {
        state->clock = label;
        ring.begin_frame(label);
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.end_frame();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        summary.add(frame);
    }
    std::ostringstream output;
    summary.write(output);
    EXPECT_NE(output.str().find("shadow,0,2,0,unavailable,unavailable\n"), std::string::npos);
    EXPECT_EQ(output.str().find("0.0000"), std::string::npos);
}

TEST(GpuPassTiming, WraparoundMapsResultsToCorrectFramesAndPasses) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    const std::array passes{timing_pass("shadow"),
                            timing_pass("gbuffer"),
                            timing_pass("lighting"),
                            timing_pass("final_blit")};
    for (std::uint64_t index = 0; index < 12; ++index) {
        ring.begin_frame(1000 + 7 * index);
        for (const auto pass : passes) {
            ring.begin_pass(pass);
            state->clock += (100 * index + pass + 1) * 1000000 - 1;
            ring.end_pass(pass);
        }
        ring.end_frame();
        // Delay completion by up to three frames, across every ring slot.
        state->ready = index % 3 == 2;
        ring.poll();
        state->ready = false;
    }
    GpuPassTimingFrame frame;
    std::uint64_t count = 0;
    while (ring.pop(frame)) {
        EXPECT_EQ(frame.frame, 1000 + 7 * count);
        EXPECT_EQ(frame.sequence, count);
        EXPECT_EQ(frame.status, GpuPassTimingStatus::Ok);
        std::ostringstream expected;
        expected << frame.frame << ',' << count << ",ok";
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            expected << ',';
            if (std::find(passes.begin(), passes.end(), pass) != passes.end()) {
                ASSERT_TRUE(frame.ms[pass].has_value());
                const auto duration = 100 * count + pass + 1;
                const double milliseconds = frame.ms[pass].value_or(-1.0);
                EXPECT_DOUBLE_EQ(milliseconds, static_cast<double>(duration)) << kPassNames[pass];
                expected << duration << ".0000";
            } else {
                EXPECT_FALSE(frame.ms[pass].has_value());
                expected << (gpu_pass_timing_covered(pass) ? "not_run" : "not_instrumented");
            }
        }
        expected << '\n';
        std::ostringstream actual;
        write_gpu_pass_timing_csv_row(actual, frame);
        EXPECT_EQ(actual.str(), expected.str());
        ++count;
    }
    EXPECT_EQ(count, 12u);
    EXPECT_EQ(ring.dropped_frames(), 0u);
    EXPECT_EQ(state->invalid_reads, 0);
}

TEST(GpuPassTiming, UnsupportedBackendReportsUnavailable) {
    auto state = std::make_shared<FakeTimestampState>();
    state->supported = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    EXPECT_TRUE(ring.enabled());
    EXPECT_FALSE(ring.supported());
    GpuPassTimingSummary summary;
    for (std::uint64_t label = 90; label < 93; ++label) {
        ring.begin_frame(label);
        ring.begin_pass(0);
        ring.end_pass(0);
        ring.end_frame();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, label);
        EXPECT_EQ(frame.sequence, 0u);
        EXPECT_EQ(frame.status, GpuPassTimingStatus::Unsupported);
        for (const auto& value : frame.ms)
            EXPECT_FALSE(value.has_value());
        const auto cells = timing_cells(frame);
        EXPECT_EQ(cells[2], "unsupported");
        EXPECT_EQ(cells[3], "unavailable");
        summary.add(frame);
    }
    ring.shutdown();
    EXPECT_EQ(state->calls, 1);
    EXPECT_EQ(state->creates, 0);
    EXPECT_EQ(state->stamps, 0);
    std::ostringstream output;
    summary.write(output);
    EXPECT_NE(output.str().find("shadow,0,3,0,unavailable,unavailable\n"), std::string::npos);
}

TEST(GpuPassTiming, DisabledRingIssuesNoBackendCalls) {
    auto state = std::make_shared<FakeTimestampState>();
    {
        GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
        ring.initialize(false);
        EXPECT_FALSE(ring.enabled());
        EXPECT_FALSE(ring.supported());
        for (std::uint64_t label = 0; label < 20; ++label) {
            ring.begin_frame(label);
            ring.begin_pass(0);
            ring.end_pass(0);
            ring.end_frame();
            ring.poll();
            GpuPassTimingFrame frame;
            EXPECT_FALSE(ring.pop(frame));
            ring.shutdown();
        }
        EXPECT_EQ(ring.dropped_frames(), 0u);
        EXPECT_EQ(ring.lost_results(), 0u);
    }
    EXPECT_EQ(state->calls, 0);
}

TEST(GpuPassTiming, RepeatedPassIsUnavailable) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    for (const bool repeat_begin : {false, true}) {
        ring.begin_frame(50);
        ring.begin_pass(0);
        if (repeat_begin)
            ring.begin_pass(0);
        ring.end_pass(0);
        if (!repeat_begin)
            ring.end_pass(0);
        ring.end_frame();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_TRUE(frame.issued[0]);
        EXPECT_FALSE(frame.ms[0].has_value());
        EXPECT_FALSE(frame.cpu_ms[0].has_value());
        EXPECT_EQ(timing_cells(frame)[3], "unavailable");
    }
    EXPECT_EQ(state->reads, 4); // Only the two enclosing frame pairs were read.
}

TEST(GpuPassTiming, UnfinishedSecondIntervalCannotReuseFirstCpuTime) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_frame(1);
    ring.begin_pass(0);
    ring.end_pass(0);
    ring.begin_pass(0);
    ring.end_frame();
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_FALSE(frame.ms[0].has_value());
    EXPECT_FALSE(frame.cpu_ms[0].has_value());
}

struct PassClock {
    using time_point = std::chrono::steady_clock::time_point;
    static time_point& now() {
        static time_point time;
        return time;
    }
};

TEST(GpuPassTiming, GroupCpuAndGpuIntervalsFollowNormalSwapsAcrossDelayedWrap) {
    auto state = std::make_shared<FakeTimestampState>();
    state->ready = false;
    GpuPassTimingRing<FakeTimestamps, PassClock> ring(FakeTimestamps{state});
    ring.initialize(true);
    static_assert(kGpuPassTimingFrameRing >= 3);
    ring.end_presentation(); // Boot swap, no frame attribution.
    GpuPassTimingSummary summary;
    GpuPassTimingFrame frame;
    std::uint64_t expected = 0;
    for (std::uint64_t swap = 1; swap <= 12; ++swap) {
        ring.begin_presentation();
        const auto ui = ring.begin_group("UI");
        const auto inner = ring.begin_group("rml_ui");
        PassClock::now() += std::chrono::milliseconds(swap);
        state->clock += 1999999;
        ring.end_pass(inner);
        PassClock::now() += std::chrono::milliseconds(1);
        ring.end_pass(ui);
        ring.end_presentation(swap);
        EXPECT_FALSE(ring.pop(frame));
        if (swap % 3 != 0)
            continue;
        state->ready = true;
        ring.poll();
        state->ready = false;
        while (ring.pop(frame)) {
            EXPECT_EQ(frame.frame, expected + 1);
            EXPECT_EQ(frame.attribution_frame, expected);
            if (expected != 0) {
                EXPECT_EQ(frame.cpu_ms.at(ui), static_cast<double>(expected + 1));
                EXPECT_EQ(frame.cpu_ms.at(inner), static_cast<double>(expected));
                EXPECT_EQ(frame.ms.at(inner), 2.0);
                std::ostringstream rows;
                write_pass_attribution(rows, frame);
                const auto prefix = std::to_string(expected + 1) + "," + std::to_string(expected);
                EXPECT_NE(rows.str().find(prefix + ",ok,rml_ui," + std::to_string(expected) +
                                          ".0000,2.0000,UI\n"),
                          std::string::npos);
            }
            summary.add(frame);
            ++expected;
        }
    }
    EXPECT_EQ(expected, 13u);
    EXPECT_EQ(state->invalid_reads, 0);
    EXPECT_EQ(ring.dropped_frames(), 0u);
    std::ostringstream report;
    summary.write_paired(report);
    EXPECT_NE(report.str().find("rml_ui,12,0,1,2.0000,2.0000,12,6.5000,11.8900\n"),
              std::string::npos);
}

TEST(GpuPassTiming, SoftwareOrPendingGpuKeepsCpuWithoutInventingAGpuValue) {
    for (const bool hardware : {false, true}) {
        auto state = std::make_shared<FakeTimestampState>();
        state->ready = false;
        GpuPassTimingRing<FakeTimestamps, PassClock> ring(FakeTimestamps{state});
        ring.initialize(true, hardware);
        ring.begin_presentation();
        const auto pass = ring.begin_group("far_lod");
        PassClock::now() += std::chrono::milliseconds(3);
        ring.end_pass(pass);
        ring.end_presentation(7);
        ring.finish_presentations();
        GpuPassTimingFrame frame;
        ASSERT_TRUE(ring.pop(frame));
        std::ostringstream rows;
        write_pass_attribution(rows, frame);
        EXPECT_EQ(rows.str(),
                  hardware ? "1,7,dropped,far_lod,3.0000,unavailable,\n"
                           : "1,7,unsupported,far_lod,3.0000,unavailable,\n");
        GpuPassTimingSummary summary;
        summary.add(frame);
        std::ostringstream report;
        summary.write_paired(report);
        EXPECT_NE(report.str().find("far_lod,0,1,0,unavailable,unavailable,1,3.0000,3.0000\n"),
                  std::string::npos);
        EXPECT_NE(report.str().find("UI,0,0,1,unavailable,unavailable,0,unavailable,unavailable\n"),
                  std::string::npos);
        EXPECT_EQ(state->reads, 0);
        if (!hardware) {
            EXPECT_EQ(state->calls, 0);
        }
        EXPECT_FALSE(ring.pop(frame));
    }
}

TEST(GpuPassTiming, PairedAttributionCoversScatterWithoutChangingLegacyColumns) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_frame(1);
    for (const std::string_view name : {"foliage_count", "foliage_prefix", "foliage_emit"}) {
        const auto pass = timing_pass(name);
        EXPECT_FALSE(gpu_pass_timing_covered(pass));
        EXPECT_EQ(ring.begin_group(name), pass);
        state->clock += 1999999;
        ring.end_pass(pass);
    }
    ring.begin_pass(std::numeric_limits<std::size_t>::max());
    ring.end_pass(std::numeric_limits<std::size_t>::max());
    ring.end_frame();
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    const Luminumbra::TestSupport::ScopedTempFile temp("gpu_scatter_", ".csv");
    const auto logs = temp.Path().parent_path() / "logs";
    GpuPassTimingRecorder recorder(true, logs, {});
    ASSERT_TRUE(recorder.record(frame));
    ASSERT_TRUE(recorder.finish());
    const auto paired = read_timing_file(logs / "pass-attribution.csv");
    const auto summary = read_timing_file(logs / "pass-attribution-summary.csv");
    const auto cells = timing_cells(frame);
    for (const std::string_view name : {"foliage_count", "foliage_prefix", "foliage_emit"}) {
        const auto pass = timing_pass(name);
        EXPECT_TRUE(frame.issued[pass]);
        EXPECT_EQ(frame.ms[pass], 2.0);
        EXPECT_NE(paired.find("," + std::string(name) + ","), std::string::npos);
        EXPECT_NE(summary.find(std::string(name) + ",1,0,0,2.0000,2.0000,"), std::string::npos);
        EXPECT_EQ(cells[3 + pass], "not_instrumented");
    }
    EXPECT_EQ(state->stamps, 8);
}

TEST(GpuPassTiming, EveryPassAttributionRowHasTheHeadersColumnsAndNamesItsParent) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    const auto count = timing_pass("foliage_count");
    const auto prefix = timing_pass("foliage_prefix");
    const auto emit = timing_pass("foliage_emit");
    ring.begin_frame(1);
    ring.begin_pass(count);
    ring.begin_pass(prefix);
    ring.end_pass(prefix);
    ring.end_pass(count);
    ring.begin_pass(emit);
    ring.end_pass(emit);
    ring.end_frame();
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));

    const Luminumbra::TestSupport::ScopedTempFile temp("gpu_parent_", ".csv");
    const auto logs = temp.Path().parent_path() / "parent_logs";
    GpuPassTimingRecorder recorder(true, logs, {});
    ASSERT_TRUE(recorder.record(frame));
    ASSERT_TRUE(recorder.finish());
    std::istringstream lines(read_timing_file(logs / "pass-attribution.csv"));
    std::string header;
    ASSERT_TRUE(std::getline(lines, header));
    EXPECT_TRUE(header.ends_with(",parent")) << header;
    const auto columns = std::ranges::count(header, ',');
    std::map<std::string, std::string> parents;
    for (std::string line; std::getline(lines, line);) {
        EXPECT_EQ(std::ranges::count(line, ','), columns) << line;
        std::istringstream cells(line);
        std::string pass;
        for (int cell = 0; cell < 4; ++cell)
            std::getline(cells, pass, ',');
        parents[pass] = line.substr(line.rfind(',') + 1);
    }
    const std::map<std::string, std::string> expected{
        {"foliage_count", ""}, {"foliage_emit", ""}, {"foliage_prefix", "foliage_count"}};
    EXPECT_EQ(parents, expected);
}

TEST(GpuPassTiming, SummaryReportsPercentilesPerPass) {
    GpuPassTimingSummary summary;
    const std::vector<double> durations{1, 2, 4, 8, 16};
    for (const double duration : durations) {
        GpuPassTimingFrame frame;
        frame.issued[0] = true;
        frame.ms[0] = duration;
        frame.issued[1] = true;
        frame.ms[1] = duration * 2;
        summary.add(frame);
    }
    GpuPassTimingFrame missing;
    missing.issued[0] = true;
    summary.add(missing);
    GpuPassTimingFrame dropped;
    dropped.status = GpuPassTimingStatus::Dropped;
    summary.add(dropped);
    std::ostringstream output;
    summary.write(output);
    std::ostringstream expected;
    expected << "shadow,5,2,0,";
    write_gpu_pass_timing_number(expected, percentile(durations, 0.5));
    expected << ',';
    write_gpu_pass_timing_number(expected, percentile(durations, 0.99));
    expected << '\n';
    EXPECT_NE(output.str().find(expected.str()), std::string::npos);
    EXPECT_NE(output.str().find("gbuffer,5,1,1,8.0000,31.3600\n"), std::string::npos);
    EXPECT_NE(output.str().find("ssao,0,1,6,unavailable,unavailable\n"), std::string::npos);
    EXPECT_TRUE(output.str().starts_with(
        "pass,frames_with_value,frames_unavailable,frames_not_run,p50_ms,p99_ms\n"));
    EXPECT_EQ(summary.samples_not_stored(), 0u);
}

TEST(GpuPassTiming, SummaryBoundsStoredSamplesAndCountsOverflow) {
    GpuPassTimingSummary summary;
    GpuPassTimingFrame frame;
    frame.issued[0] = true;
    frame.ms[0] = 2.0;
    for (std::size_t index = 0; index < 65540; ++index)
        summary.add(frame);
    EXPECT_EQ(summary.samples_not_stored(), 4u);
    std::ostringstream output;
    summary.write(output);
    EXPECT_NE(output.str().find("shadow,65540,0,0,2.0000,2.0000\n"), std::string::npos);
    EXPECT_NE(output.str().find("samples_not_stored,4,0,0,unavailable,unavailable\n"),
              std::string::npos);
}

TEST(GpuPassTiming, SummaryReservoirRepresentsShiftedWholeRun) {
    GpuPassTimingSummary summary;
    GpuPassTimingFrame frame;
    frame.issued[0] = true;
    for (std::uint64_t index = 0; index < 262144; ++index) {
        frame.ms[0] = index < 65536 ? 1.0 : 5.0;
        summary.add(frame);
    }
    std::ostringstream output;
    summary.write(output);
    const auto cells = timing_summary_cells(output.str(), "shadow");
    EXPECT_EQ(std::stoull(cells[1]), 262144u);
    EXPECT_GT(std::stod(cells[4]), 4.0);
    EXPECT_EQ(cells[5], "5.0000");
    EXPECT_EQ(summary.samples_not_stored(), 196608u);
    EXPECT_EQ(timing_summary_cells(output.str(), "samples_not_stored")[1], "196608");
}

TEST(GpuPassTiming, SummaryReservoirIsDeterministicAndIndependentPerPass) {
    GpuPassTimingSummary first;
    GpuPassTimingSummary second;
    GpuPassTimingSummary isolated;
    for (std::uint64_t index = 0; index < 196608; ++index) {
        GpuPassTimingFrame frame;
        frame.issued[0] = true;
        frame.ms[0] = static_cast<double>((index * 17) % 32) + (index < 65536 ? 0.0 : 1000.0);
        if (index % 5 != 0) {
            frame.issued[1] = true;
            frame.ms[1] = static_cast<double>((index * 31 + 7) % 4096) / 8.0;
        }
        if (index < 128) {
            frame.issued[2] = true;
            frame.ms[2] = static_cast<double>(index * 3 + 1);
        }
        first.add(frame);
        second.add(frame);
        frame.issued[0] = false;
        frame.ms[0].reset();
        isolated.add(frame);
    }
    std::ostringstream first_output, second_output, isolated_output;
    first.write(first_output);
    second.write(second_output);
    isolated.write(isolated_output);
    EXPECT_EQ(first_output.str(), second_output.str());
    EXPECT_EQ(timing_summary_cells(first_output.str(), "gbuffer"),
              timing_summary_cells(isolated_output.str(), "gbuffer"));
    EXPECT_EQ(timing_summary_cells(first_output.str(), "ssao"),
              timing_summary_cells(isolated_output.str(), "ssao"));
    EXPECT_GT(std::stod(timing_summary_cells(first_output.str(), "shadow")[4]), 500.0);
    EXPECT_GT(std::stoull(timing_summary_cells(first_output.str(), "gbuffer")[1]), 65536u);
}

TEST(GpuPassTiming, SummaryReservoirStartsOnlyBeyondCapacity) {
    GpuPassTimingSummary summary;
    GpuPassTimingFrame frame;
    frame.issued[0] = true;
    std::vector<double> durations;
    durations.reserve(65536);
    for (std::uint64_t index = 1; index <= 65536; ++index) {
        frame.ms[0] = static_cast<double>(index);
        durations.push_back(static_cast<double>(index));
        summary.add(frame);
    }
    std::ostringstream output;
    summary.write(output);
    const auto cells = timing_summary_cells(output.str(), "shadow");
    for (const auto& [column, fraction] : {std::pair{4u, 0.5}, std::pair{5u, 0.99}}) {
        std::ostringstream expected;
        write_gpu_pass_timing_number(expected, percentile(durations, fraction));
        EXPECT_EQ(cells[column], expected.str());
    }
    EXPECT_EQ(cells[1], "65536");
    EXPECT_EQ(summary.samples_not_stored(), 0u);
    frame.ms[0] = 1000000.0;
    summary.add(frame);
    std::ostringstream overflow_output;
    summary.write(overflow_output);
    const auto overflow_cells = timing_summary_cells(overflow_output.str(), "shadow");
    EXPECT_EQ(overflow_cells[1], "65537");
    EXPECT_EQ(overflow_cells[2], "0");
    EXPECT_EQ(overflow_cells[3], "0");
    EXPECT_EQ(summary.samples_not_stored(), 1u);
    // This seeded first replacement is above the median and below p99.
    EXPECT_EQ(overflow_cells[4], cells[4]);
    EXPECT_GT(std::stod(overflow_cells[5]), std::stod(cells[5]));
}

TEST(GpuPassTiming, OpenFramesIncompletePairsAndReversedTimestampsAreHonest) {
    auto state = std::make_shared<FakeTimestampState>();
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    ring.begin_pass(0);
    ring.end_pass(0);
    EXPECT_EQ(state->stamps, 0);
    ring.begin_frame(1);
    ring.begin_pass(0); // No end.
    ring.end_pass(1);   // No begin.
    ring.begin_pass(4);
    state->clock = 0;
    ring.end_pass(4);    // Clock moves backwards.
    ring.begin_frame(2); // Implicitly closes frame 1.
    ring.end_frame();
    ring.end_frame(); // Idempotent.
    GpuPassTimingFrame frame;
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 1u);
    for (const std::size_t pass : {std::size_t{0}, std::size_t{1}, std::size_t{4}}) {
        EXPECT_TRUE(frame.issued[pass]);
        EXPECT_FALSE(frame.ms[pass].has_value());
    }
    ASSERT_TRUE(ring.pop(frame));
    EXPECT_EQ(frame.frame, 2u);
    EXPECT_FALSE(ring.pop(frame));
    ring.shutdown();
    ring.shutdown();
    EXPECT_EQ(state->destroys, static_cast<int>(kGpuPassTimingFrameRing));
    EXPECT_EQ(state->invalid_reads, 0);
}

TEST(GpuPassTiming, ResultFifoOverwritesOldestAndCountsLoss) {
    auto state = std::make_shared<FakeTimestampState>();
    state->supported = false;
    GpuPassTimingRing<FakeTimestamps> ring(FakeTimestamps{state});
    ring.initialize(true);
    for (std::uint64_t label = 0; label < 22; ++label) {
        ring.begin_frame(label);
        ring.end_frame();
    }
    EXPECT_EQ(ring.lost_results(), 6u);
    GpuPassTimingFrame frame;
    for (std::uint64_t label = 6; label < 22; ++label) {
        ASSERT_TRUE(ring.pop(frame));
        EXPECT_EQ(frame.frame, label);
    }
    EXPECT_FALSE(ring.pop(frame));
}

TEST(GpuPassTiming, RecorderDisabledCreatesNoFiles) {
    const Luminumbra::TestSupport::ScopedTempFile temporary("gpu_timing_disabled_", ".csv");
    const auto logs = temporary.Path().parent_path() / "logs";
    GpuPassTimingRecorder recorder(false, logs, {});
    EXPECT_FALSE(recorder.active());
    EXPECT_TRUE(recorder.record(GpuPassTimingFrame{}));
    EXPECT_TRUE(recorder.finish());
    EXPECT_TRUE(recorder.finish());
    EXPECT_FALSE(std::filesystem::exists(logs));
}

TEST(GpuPassTiming, RecorderWritesRowsAndSummary) {
    const Luminumbra::TestSupport::ScopedTempFile temporary("gpu_timing_recorder_", ".csv");
    const auto logs = temporary.Path().parent_path() / "logs";
    const std::string report = R"({"gl_renderer":{"software":true}})";
    GpuPassTimingRecorder recorder(true, logs, report);
    ASSERT_TRUE(recorder.active());
    GpuPassTimingFrame frame;
    frame.frame = 1007;
    frame.sequence = 1;
    frame.issued[0] = true;
    frame.ms[0] = 2.5;
    EXPECT_TRUE(recorder.record(frame));
    EXPECT_TRUE(recorder.finish());
    EXPECT_TRUE(recorder.finish());
    EXPECT_FALSE(recorder.active());
    EXPECT_FALSE(recorder.record(frame));
    std::ostringstream expected;
    write_gpu_pass_timing_csv_header(expected);
    write_gpu_pass_timing_csv_row(expected, frame);
    EXPECT_EQ(read_timing_file(logs / "gpu-pass-timing.csv"), expected.str());
    EXPECT_EQ(read_timing_file(logs / "gpu-pass-timing.json"), report + "\n");
    const auto summary = read_timing_file(logs / "gpu-pass-timing-summary.csv");
    EXPECT_NE(summary.find("shadow,1,0,0,2.5000,2.5000\n"), std::string::npos);
    EXPECT_NE(summary.find("gbuffer,0,0,1,unavailable,unavailable\n"), std::string::npos);
}

TEST(GpuPassTiming, RecorderReportsOpenAndSummaryFailures) {
    const Luminumbra::TestSupport::ScopedTempFile temporary("gpu_timing_failure_", ".csv");
    {
        std::ofstream blocker(temporary.Path());
        blocker << "block directory creation";
    }
    GpuPassTimingRecorder failed(false, temporary.Path(), {});
    EXPECT_TRUE(failed.finish());
    GpuPassTimingRecorder blocked(true, temporary.Path(), {});
    EXPECT_FALSE(blocked.active());
    EXPECT_FALSE(blocked.record(GpuPassTimingFrame{}));
    EXPECT_FALSE(blocked.finish());
    EXPECT_FALSE(blocked.finish());
    const auto logs = temporary.Path().parent_path() / "logs";
    const std::string report = R"({"gl_renderer":{"software":true}})";
    GpuPassTimingRecorder recorder(true, logs, report);
    ASSERT_TRUE(recorder.active());
    EXPECT_TRUE(recorder.record(GpuPassTimingFrame{}));
    std::filesystem::create_directory(logs / "gpu-pass-timing-summary.csv");
    EXPECT_FALSE(recorder.finish());
    EXPECT_FALSE(recorder.finish());
}

TEST(GpuQueryRingWidth, IntervalsAcrossNarrowCounterWrapAreProduced) {
    constexpr std::uint64_t kWrap32 = std::uint64_t{1} << 32;
    // Stamps land at wrap-1.5ms, wrap-0.5ms, wrap+0.5ms, wrap+1.5ms: the pass and the frame both
    // cross the 32-bit wrap.
    auto samples = run_query_ring_frame<WrapQueries>(32, kWrap32 - 2500000);
    const auto& sample = samples.at(7);
    ASSERT_TRUE(sample.gpu.has_value());
    EXPECT_DOUBLE_EQ(sample.gpu.value_or(-1.0), 3.0);
    ASSERT_TRUE(sample.passes[1].has_value());
    EXPECT_DOUBLE_EQ(sample.passes[1].value_or(-1.0), 1.0);
    ASSERT_TRUE(sample.passSum.has_value());
    EXPECT_DOUBLE_EQ(sample.passSum.value_or(-1.0), 1.0);
    // A 30-bit counter wraps the same way.
    auto narrow = run_query_ring_frame<WrapQueries>(30, (std::uint64_t{1} << 30) - 2500000);
    ASSERT_TRUE(narrow.at(7).gpu.has_value());
    EXPECT_DOUBLE_EQ(narrow.at(7).gpu.value_or(-1.0), 3.0);
    ASSERT_TRUE(narrow.at(7).passSum.has_value());
}

TEST(GpuQueryRingWidth, NonWrappingIntervalsAreUnchangedAtEveryWidth) {
    for (const unsigned bits : {30u, 32u, 48u, 64u}) {
        auto samples = run_query_ring_frame<WrapQueries>(bits, 0);
        const auto& sample = samples.at(7);
        ASSERT_TRUE(sample.gpu.has_value()) << bits;
        EXPECT_DOUBLE_EQ(sample.gpu.value_or(-1.0), 3.0) << bits;
        ASSERT_TRUE(sample.passSum.has_value()) << bits;
        EXPECT_DOUBLE_EQ(sample.passSum.value_or(-1.0), 1.0) << bits;
    }
}

TEST(GpuQueryRingWidth, UnknownWidthKeepsTheNonWrappingRule) {
    constexpr std::uint64_t kWrap32 = std::uint64_t{1} << 32;
    // A backend with no counter_bits() hook assumes no wrap: a plain pair still works...
    auto plain = run_query_ring_frame<WidthlessWrapQueries>(64, 0);
    ASSERT_TRUE(plain.at(7).gpu.has_value());
    EXPECT_DOUBLE_EQ(plain.at(7).gpu.value_or(-1.0), 3.0);
    ASSERT_TRUE(plain.at(7).passSum.has_value());
    // ...and a reversed pair is unavailable, never a wrap.
    auto wrapped = run_query_ring_frame<WidthlessWrapQueries>(32, kWrap32 - 2500000);
    EXPECT_FALSE(wrapped.at(7).gpu.has_value());
    EXPECT_FALSE(wrapped.at(7).passSum.has_value());
    // A backend that reports width zero has no usable counter: every interval is unavailable.
    auto zero = run_query_ring_frame<WrapQueries>(0, 0);
    EXPECT_FALSE(zero.at(7).gpu.has_value());
    EXPECT_FALSE(zero.at(7).passSum.has_value());
}

TEST(GpuQueryRingWidth, OutOfWidthResultsStayUnavailable) {
    // Results wider than the advertised counter are not trusted, so no interval is produced.
    auto wide = run_query_ring_frame<WrapQueries>(30, (std::uint64_t{1} << 30) - 2500000, true);
    EXPECT_FALSE(wide.at(7).gpu.has_value());
    EXPECT_FALSE(wide.at(7).passSum.has_value());
}
