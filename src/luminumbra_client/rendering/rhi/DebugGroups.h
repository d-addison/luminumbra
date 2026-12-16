#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Luminumbra::Rendering::Rhi {

// Debug markers follow the command stream. An unsupported push is a no-op.
bool push_debug_group(const char* label);
void pop_debug_group();
int debug_group_depth();

// Only the render thread borrows its pipeline between begin and end/discard.
// Keep the timing callbacks independent of marker availability.
struct GroupTiming {
    void* owner = nullptr;
    std::size_t (*begin)(void*, std::string_view) = nullptr;
    void (*end)(void*, std::size_t) = nullptr;
    std::uint64_t attribution_frame = 0;
};

inline GroupTiming& group_timing() {
    static thread_local GroupTiming timing;
    return timing;
}

// RAII scoped group: balance is guaranteed even if a pass early-returns.
struct ScopedDebugGroup {
    explicit ScopedDebugGroup(const char* label)
        : pushed_(push_debug_group(label)) {
        const auto& timing = group_timing();
        if (timing.owner)
            pass_ = timing.begin(timing.owner, label);
    }
    ~ScopedDebugGroup() {
        const auto& timing = group_timing();
        if (timing.owner)
            timing.end(timing.owner, pass_);
        if (pushed_)
            pop_debug_group();
    }
    ScopedDebugGroup(const ScopedDebugGroup&) = delete;
    ScopedDebugGroup& operator=(const ScopedDebugGroup&) = delete;

private:
    bool pushed_;
    std::size_t pass_ = static_cast<std::size_t>(-1);
};

// Capture-only scopes for calls outside the frame graph and substeps of
// already timed passes. These must not issue a second set of timestamp queries.
struct ScopedDebugMarker {
    explicit ScopedDebugMarker(const char* label)
        : pushed_(push_debug_group(label)) {}
    ~ScopedDebugMarker() {
        if (pushed_)
            pop_debug_group();
    }
    ScopedDebugMarker(const ScopedDebugMarker&) = delete;
    ScopedDebugMarker& operator=(const ScopedDebugMarker&) = delete;

private:
    bool pushed_;
};

} // namespace Luminumbra::Rendering::Rhi
