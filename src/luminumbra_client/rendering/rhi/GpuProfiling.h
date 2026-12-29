#pragma once

#include "../../app/GpuPassTiming.h"
#include "RhiResource.h"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering::Rhi {

// Identifies the live command stream. A requested startup backend or a detected
// capture DLL cannot identify which API is submitting the frame.
enum class GraphicsApi {
    OpenGL,
    Vulkan,
    D3D12
};

using Client::Measurement::kAttributedPassNames;

// The query handle belongs to the adapter (GL timestamps, Vulkan query pool
// slots or D3D12 heap indices). Poll without waiting. Cache resolved values in
// nanoseconds, converting device ticks using the queue's timestamp frequency.
// A copied adapter must still refer to the same queue.
template<class Adapter>
concept PassTimingQueryBackend =
    std::copy_constructible<Adapter> && requires(Adapter& adapter,
                                                 typename Adapter::Query* queries,
                                                 std::size_t count,
                                                 typename Adapter::Query query,
                                                 const typename Adapter::Query* retired) {
        { adapter.supported() } -> std::convertible_to<bool>;
        { adapter.counter_bits() } -> std::convertible_to<unsigned>;
        adapter.create(queries, count);
        adapter.destroy(retired, count);
        adapter.stamp(query);
        { adapter.available(query) } -> std::convertible_to<bool>;
        { adapter.result(query) } -> std::convertible_to<std::uint64_t>;
    };

struct ProfilingDevice {
    std::string vendor;
    std::string renderer;
    std::string version;
    bool software = false;
};

std::string GpuTimingReport(const ProfilingDevice& device);
// Unknown names return kAttributedPassNames.size() and issue no queries.
std::size_t AttributedPassIndex(std::string_view name);

// One opt-in session per queue. The same ring, recorder and summary writers
// serve the GL client and adapters with different native query types.
template<PassTimingQueryBackend Queries, class Clock = std::chrono::steady_clock>
class GpuProfilingSession {
public:
    GpuProfilingSession(const Queries& queries,
                        const ProfilingDevice& device,
                        const std::filesystem::path& logs)
        : timing_(queries)
        , recorder_(true, logs, GpuTimingReport(device)) {
        timing_.initialize(true, !device.software);
    }

    void BeginPresentation() {
        timing_.begin_presentation();
        open_ = timing_.enabled();
    }
    bool BeginPass(std::string_view name) {
        const auto pass = AttributedPassIndex(name);
        if (!open_ || pass == kAttributedPassNames.size())
            return false;
        timing_.begin_pass(pass);
        return true;
    }
    bool EndPass(std::string_view name) {
        const auto pass = AttributedPassIndex(name);
        if (!open_ || pass == kAttributedPassNames.size())
            return false;
        timing_.end_pass(pass);
        return true;
    }
    void DiscardPresentation() {
        timing_.discard_presentation();
        open_ = false;
    }
    bool EndPresentation(std::uint64_t attribution_frame = 0) {
        if (!open_)
            return false;
        open_ = false;
        timing_.end_presentation(attribution_frame);
        return Drain();
    }
    // Call before retiring the queue. Unresolved samples are reported as dropped.
    bool Finish() {
        open_ = false;
        timing_.finish_presentations();
        Drain();
        timing_.shutdown();
        return recorder_.finish() && writes_ok_;
    }

private:
    bool Drain() {
        Client::Measurement::GpuPassTimingFrame frame;
        while (timing_.pop(frame)) {
            if (writes_ok_ && !recorder_.record(frame))
                writes_ok_ = false;
        }
        return writes_ok_;
    }

    Client::Measurement::GpuPassTimingRing<Queries, Clock> timing_;
    Client::Measurement::GpuPassTimingRecorder recorder_;
    bool writes_ok_ = true;
    bool open_ = false;
};

// Bind callbacks to one command buffer/list and its device's object table.
// Vulkan adapters use vkCmdBeginDebugUtilsLabelEXT, vkCmdEndDebugUtilsLabelEXT
// and vkSetDebugUtilsObjectNameEXT. D3D12 uses PIXBeginEvent, PIXEndEvent and
// SetName. A failed push must leave the native stack unchanged.
struct GpuMarkerSink {
    std::function<bool(const char*)> push;
    std::function<void()> pop;
    std::function<bool(RhiResourceKind, std::uint64_t, const std::string&)> label;
};

// The GL adapter accepts materialized buffer, texture and program names.
GpuMarkerSink OpenGlMarkerSink();

struct GpuMarkerSinks {
    GpuMarkerSink opengl;
    GpuMarkerSink vulkan;
    GpuMarkerSink d3d12;
};

// Markers are independent of timestamp support and synchronous driver logging.
class GpuDebugMarkers {
public:
    GpuDebugMarkers(GraphicsApi api, GpuMarkerSinks sinks);
    GpuDebugMarkers(const GpuDebugMarkers&) = delete;
    GpuDebugMarkers& operator=(const GpuDebugMarkers&) = delete;
    ~GpuDebugMarkers();

    bool PushDebugGroup(const char* name);
    bool PopDebugGroup();
    bool LabelResource(RhiResourceKind kind, std::uint64_t id, const std::string& label);

private:
    GpuMarkerSink sink_;
    std::size_t depth_ = 0;
};

} // namespace Luminumbra::Rendering::Rhi
