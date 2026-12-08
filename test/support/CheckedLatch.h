#pragma once

#include <atomic>
#include <cstddef>
#include <gtest/gtest.h>
#include <latch>

namespace Luminumbra::Test {

// std::latch whose count_down precondition (update <= counter) fails the test on
// every toolchain. libstdc++ lets the counter go negative silently, while the MSVC
// STL fast-fails the whole test binary (0xc0000409) with no test output.
class CheckedLatch {
public:
    explicit CheckedLatch(std::ptrdiff_t expected)
        : latch_(expected)
        , remaining_(expected) {}

    void count_down(std::ptrdiff_t update = 1) {
        if (remaining_.fetch_sub(update) < update) {
            ADD_FAILURE() << "latch counted down past zero; the MSVC STL aborts here";
            return;
        }
        latch_.count_down(update);
    }
    [[nodiscard]] bool try_wait() const noexcept {
        return latch_.try_wait();
    }
    void wait() const {
        latch_.wait();
    }

private:
    std::latch latch_;
    std::atomic<std::ptrdiff_t> remaining_;
};

} // namespace Luminumbra::Test
