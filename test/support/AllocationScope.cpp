#include "AllocationScope.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {
struct AllocationState {
    bool enabled = false;
    std::size_t calls = 0;
};

AllocationState& Allocations() noexcept {
    static thread_local AllocationState state;
    return state;
}

std::atomic<std::size_t>& ProcessScopeDepth() noexcept {
    static std::atomic<std::size_t> depth{0};
    return depth;
}

std::atomic<std::size_t>& ProcessAllocationCalls() noexcept {
    static std::atomic<std::size_t> calls{0};
    return calls;
}

void FreeAligned(void* storage) noexcept {
#if defined(_WIN32)
    ::_aligned_free(storage);
#else
    std::free(storage);
#endif
}
} // namespace

void* operator new(std::size_t size) {
    if (void* storage = std::malloc(size == 0 ? 1 : size)) {
        Luminumbra::TestSupport::RecordAllocation();
        return storage;
    }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    return ::operator new(size);
}
void operator delete(void* storage) noexcept {
    std::free(storage);
}
void operator delete[](void* storage) noexcept {
    ::operator delete(storage);
}
void operator delete(void* storage, std::size_t) noexcept {
    ::operator delete(storage);
}
void operator delete[](void* storage, std::size_t) noexcept {
    ::operator delete(storage);
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    void* storage = nullptr;
#if defined(_WIN32)
    storage = ::_aligned_malloc(size == 0 ? 1 : size, static_cast<std::size_t>(alignment));
#else
    const std::size_t valid_alignment =
        std::max(static_cast<std::size_t>(alignment), sizeof(void*));
    if (::posix_memalign(&storage, valid_alignment, size == 0 ? 1 : size) != 0) {
        storage = nullptr;
    }
#endif
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    Luminumbra::TestSupport::RecordAllocation();
    return storage;
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}
void operator delete(void* storage, std::align_val_t) noexcept {
    FreeAligned(storage);
}
void operator delete[](void* storage, std::align_val_t alignment) noexcept {
    ::operator delete(storage, alignment);
}
void operator delete(void* storage, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete(storage, alignment);
}
void operator delete[](void* storage, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete(storage, alignment);
}
// The standard library also allocates through the nothrow forms (for example
// std::stable_sort's temporary buffer), so they must share the replaced heap.
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return ::operator new(size, std::nothrow);
}
void operator delete(void* storage, const std::nothrow_t&) noexcept {
    ::operator delete(storage);
}
void operator delete[](void* storage, const std::nothrow_t&) noexcept {
    ::operator delete(storage);
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size, alignment);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return ::operator new(size, alignment, std::nothrow);
}
void operator delete(void* storage, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    ::operator delete(storage, alignment);
}
void operator delete[](void* storage, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    ::operator delete(storage, alignment);
}

namespace Luminumbra::TestSupport {
void RecordAllocation() noexcept {
    auto& state = Allocations();
    if (state.enabled)
        ++state.calls;
    if (ProcessScopeDepth().load(std::memory_order_relaxed) != 0)
        ProcessAllocationCalls().fetch_add(1, std::memory_order_relaxed);
}

AllocationScope::AllocationScope() {
    Allocations() = {true, 0};
}

AllocationScope::~AllocationScope() {
    Allocations().enabled = false;
}

std::size_t AllocationScope::calls() const {
    return Allocations().calls;
}

ProcessAllocationScope::ProcessAllocationScope() {
    ProcessScopeDepth().fetch_add(1, std::memory_order_acq_rel);
    m_start = ProcessAllocationCalls().load(std::memory_order_acquire);
}

ProcessAllocationScope::~ProcessAllocationScope() {
    ProcessScopeDepth().fetch_sub(1, std::memory_order_acq_rel);
}

std::size_t ProcessAllocationScope::calls() const noexcept {
    return ProcessAllocationCalls().load(std::memory_order_acquire) - m_start;
}
} // namespace Luminumbra::TestSupport
