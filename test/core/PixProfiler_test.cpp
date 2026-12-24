#include "core/Profiler.h"

#define USE_PIX
#include <WinPixEventRuntime/pix3.h>
#include <gtest/gtest.h>
#include <mutex>
#include <string>
#include <vector>

#if !defined(LUMINUMBRA_ENABLE_PIX_MARKERS) || defined(LUMINUMBRA_ENABLE_TRACY)
#error This test checks the PIX branch of Profiler.h.
#endif

namespace {

using Calls = std::vector<std::string>;

class PixProfilerTest : public ::testing::Test {
protected:
    void SetUp() override {
        FakePix::Calls().clear();
    }
};

TEST_F(PixProfilerTest, NestedScopesBeginAndEndInOrder) {
    LUMIN_PROFILE_FRAME_N("Client");
    {
        LUMIN_PROFILE_ZONE_N("Client frame");
        { LUMIN_PROFILE_ZONE_N("50% done"); }
    }
    EXPECT_EQ(
        FakePix::Calls(),
        (Calls{"mark %s Client", "begin %s Client frame", "begin %s 50% done", "end", "end"}));
}

TEST_F(PixProfilerTest, AnEarlyExitStillClosesItsScope) {
    const auto work = [] {
        LUMIN_PROFILE_ZONE();
        throw 1;
    };
    EXPECT_THROW(work(), int);
    ASSERT_EQ(FakePix::Calls().size(), 2u);
    EXPECT_EQ(FakePix::Calls().back(), "end");
}

TEST_F(PixProfilerTest, WaitsAndLocksKeepTheirMeaning) {
    std::mutex mutex;
    int evaluations = 0;
    {
        LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, mutex, "Lock wait");
        EXPECT_TRUE(lock.owns_lock());
        // The scope covers the wait for the lock, not the time it is held.
        EXPECT_EQ(FakePix::Calls(), (Calls{"begin %s Lock wait", "end"}));
    }
    EXPECT_EQ(LUMIN_PROFILE_WAIT("Present wait", ++evaluations), 1);
    EXPECT_EQ(evaluations, 1);
    EXPECT_EQ(FakePix::Calls().size(), 4u);
}

} // namespace
