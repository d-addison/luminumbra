#pragma once

#include "DeviceContext.h"
#include "Query.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Ticks to nanoseconds without overflowing on a long-running counter.
constexpr std::uint64_t ticks_to_ns(std::uint64_t ticks, std::uint64_t frequency) {
    constexpr std::uint64_t second = 1'000'000'000;
    return frequency ? ticks / frequency * second + ticks % frequency * second / frequency : 0;
}

// GPU timestamps in the shape the pass timer expects: small query names, polling
// that never waits, and results in nanoseconds. Copies share the same queries.
class GpuTimestamps {
public:
    using Query = std::uint32_t; // Zero is never a query.

    GpuTimestamps(Diligent::IRenderDevice& device, Diligent::IDeviceContext& context);

    bool supported() const;
    // The width of the nanoseconds given out here, not of the device's own counter.
    // Diligent hides that one. If it wraps inside a pass, the pair runs backwards and
    // the timer reports no value for that one frame.
    unsigned counter_bits() const {
        return supported() ? 64u : 0u;
    }
    // Writes zero for a query that could not be made.
    void create(Query* queries, int count);
    void destroy(const Query* queries, int count);
    // Records the time at which all earlier GPU work has finished.
    void stamp(Query query);
    bool available(Query query) const;
    // Zero when the result is not ready or the counter was interrupted.
    std::uint64_t result(Query query) const;

private:
    struct Slot {
        Diligent::RefCntAutoPtr<Diligent::IQuery> query;
        bool stamped = false;
    };
    struct State {
        Diligent::RefCntAutoPtr<Diligent::IRenderDevice> device;
        Diligent::RefCntAutoPtr<Diligent::IDeviceContext> context;
        std::vector<Slot> slots;
    };
    Slot* find(Query query) const;
    bool read(Query query, Diligent::QueryDataTimestamp& data) const;
    std::shared_ptr<State> state_;
};

// Names the enclosed commands in RenderDoc and in validation messages.
class DebugScope {
public:
    DebugScope(Diligent::IDeviceContext& context, const char* name)
        : context_(context) {
        context_.BeginDebugGroup(name);
    }
    ~DebugScope() {
        context_.EndDebugGroup();
    }
    DebugScope(const DebugScope&) = delete;
    DebugScope& operator=(const DebugScope&) = delete;

private:
    Diligent::IDeviceContext& context_;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
