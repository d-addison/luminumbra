#pragma once

#include "RenderWorkload.h"

#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace Luminumbra::Client::Measurement {

// Heap sampling is deliberately sparse. Do not walk allocations on the render thread.
inline std::optional<std::uint64_t> allocated_heap_bytes() {
#if defined(_WIN32)
    // HeapSummary is optional on older Windows and absent from some MinGW headers.
    // Match the HEAP_SUMMARY ABI without adding a mandatory loader dependency.
    struct Summary {
        DWORD cb;
        SIZE_T allocated, committed, reserved, max_reserve;
    };
    using Query = BOOL(WINAPI*)(HANDLE, DWORD, Summary*);
    static const auto query = reinterpret_cast<Query>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "HeapSummary")));
    Summary summary{};
    summary.cb = sizeof(summary);
    if (query && query(GetProcessHeap(), 0, &summary))
        return summary.allocated;
#elif defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 33)
    const auto info = mallinfo2();
    return info.uordblks + info.hblkhd;
#endif
#endif
    return std::nullopt;
}

struct TraversalResources {
    std::optional<std::size_t> gpu_bytes;
    std::optional<std::size_t> retired;
    std::optional<std::uint64_t> heap_bytes;

    // Serialize only after measurement, alongside the originating frame.
    void publish(nlohmann::json& frame) const {
        if (gpu_bytes)
            frame["gpu_memory_bytes"] = *gpu_bytes;
        if (retired)
            frame["chunk_geometry_quarantine"] = *retired;
        if (heap_bytes)
            frame["heap_allocated_bytes"] = *heap_bytes;
    }
};

// Like the frame attribution scopes, collect only on the presenting thread.
// A skipped render leaves both GPU counters absent, never a fabricated zero.
class TraversalResourceScope {
public:
    explicit TraversalResourceScope(TraversalResources& frame)
        : previous_(std::exchange(current_, &frame)) {}
    ~TraversalResourceScope() {
        current_ = previous_;
    }
    TraversalResourceScope(const TraversalResourceScope&) = delete;
    TraversalResourceScope& operator=(const TraversalResourceScope&) = delete;

    static TraversalResources* current() {
        return current_;
    }

private:
    inline static thread_local TraversalResources* current_ = nullptr;
    TraversalResources* previous_;
};

using TraversalResourceRecords = ObservationRecords<TraversalResources, kMaxFrames>;

} // namespace Luminumbra::Client::Measurement
