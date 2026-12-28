#include "luminumbra_common/core/Steps.h"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

namespace {
using Luminumbra::Core::Steps;

constexpr auto kNeverEnough = [] {
    return false;
};
constexpr auto kOnePart = [] {
    return true;
};

struct Trace {
    std::string text;
    bool idle = true;
    int waits = 0;
};

struct Note {
    Trace& trace;
    ~Note() {
        trace.text += '~';
    }
};

Steps Inner(Trace& trace, bool fail) {
    const Note note{trace};
    trace.text += 'b';
    co_yield Steps::Jobs{[&trace] { return trace.idle; },
                         [&trace] {
                             ++trace.waits;
                             trace.idle = true;
                         }};
    trace.text += 'c';
    if (fail)
        throw std::runtime_error("inner");
    co_return true;
}

Steps Outer(Trace& trace, bool fail = false) {
    const Note note{trace};
    trace.text += 'a';
    co_yield Steps::Pause{};
    const bool inner = co_await Inner(trace, fail);
    trace.text += 'd';
    co_yield Steps::Pause{};
    trace.text += 'e';
    co_return inner;
}

TEST(Steps, NothingRunsBeforeTheFirstPumpAndEachPumpDoesOnePart) {
    Trace trace;
    auto steps = Outer(trace);
    EXPECT_EQ(trace.text, "");
    EXPECT_EQ(steps.pump(kOnePart), 1u);
    EXPECT_EQ(trace.text, "a");
    EXPECT_EQ(steps.pump(kOnePart), 1u);
    EXPECT_EQ(trace.text, "abc~d") << "jobs that already ended do not cost a part";
    EXPECT_FALSE(steps.finished());
    EXPECT_EQ(steps.pump(kOnePart), 1u);
    ASSERT_TRUE(steps.finished());
    EXPECT_TRUE(steps.result());
    EXPECT_EQ(trace.text, "abc~de~");
    EXPECT_EQ(steps.pump(kNeverEnough), 0u);
}

TEST(Steps, APumpStopsAtRunningJobsAndNeverWaits) {
    Trace trace;
    trace.idle = false;
    auto steps = Outer(trace);
    EXPECT_EQ(steps.pump(kNeverEnough), 2u);
    EXPECT_EQ(trace.text, "ab");
    EXPECT_TRUE(steps.waiting());
    EXPECT_EQ(steps.pump(kNeverEnough), 0u);
    EXPECT_EQ(trace.waits, 0);
    trace.idle = true;
    EXPECT_FALSE(steps.waiting());
    EXPECT_EQ(steps.pump(kNeverEnough), 2u);
    EXPECT_TRUE(steps.finished());
    EXPECT_EQ(trace.waits, 0);
}

TEST(Steps, RunDoesTheSameAndWaitsForRunningJobs) {
    Trace trace;
    trace.idle = false;
    EXPECT_TRUE(Outer(trace).run());
    EXPECT_EQ(trace.text, "abc~de~");
    EXPECT_EQ(trace.waits, 1);
}

TEST(Steps, AnExceptionPassesThroughTheCallingBodyToTheResult) {
    Trace trace;
    auto steps = Outer(trace, true);
    steps.pump(kNeverEnough);
    ASSERT_TRUE(steps.finished());
    EXPECT_THROW(steps.result(), std::runtime_error);
    EXPECT_EQ(trace.text, "abc~~");
    Trace again;
    EXPECT_THROW(Outer(again, true).run(), std::runtime_error);
}

TEST(Steps, DroppingUnfinishedStepsDestroysTheirLocals) {
    Trace trace;
    trace.idle = false;
    {
        auto steps = Outer(trace);
        steps.pump(kNeverEnough);
        EXPECT_EQ(trace.text, "ab");
        auto moved = std::move(steps);
        EXPECT_EQ(trace.text, "ab");
    }
    EXPECT_EQ(trace.text, "ab~~");
    EXPECT_EQ(trace.waits, 0);
}
} // namespace
