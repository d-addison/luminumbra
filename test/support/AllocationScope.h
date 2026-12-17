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

void RecordAllocation() noexcept;
} // namespace Luminumbra::TestSupport
