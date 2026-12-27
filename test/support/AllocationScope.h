#pragma once

#include <cstddef>

// Link AllocationScope.cpp once into a dedicated test executable. Counts
// allocation calls on the calling thread, even if the memory is freed in scope.
namespace Luminumbra::TestSupport {
class AllocationScope {
public:
    AllocationScope();
    ~AllocationScope();
    AllocationScope(const AllocationScope&) = delete;
    AllocationScope& operator=(const AllocationScope&) = delete;
    [[nodiscard]] std::size_t calls() const;
};

// Counts allocation calls across every thread while in scope (including job
// workers). Use in dedicated test executables without unrelated allocating threads.
class ProcessAllocationScope {
public:
    ProcessAllocationScope();
    ~ProcessAllocationScope();
    ProcessAllocationScope(const ProcessAllocationScope&) = delete;
    ProcessAllocationScope& operator=(const ProcessAllocationScope&) = delete;
    [[nodiscard]] std::size_t calls() const noexcept;

private:
    std::size_t m_start = 0;
};

void RecordAllocation() noexcept;
} // namespace Luminumbra::TestSupport
