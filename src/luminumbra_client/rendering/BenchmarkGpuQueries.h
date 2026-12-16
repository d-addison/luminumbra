#pragma once

#include "luminumbra_client/app/RenderMeasurement.h"
#include "rhi/Timestamps.h"

namespace Luminumbra::Rendering {

using BenchmarkGpuQueries = Client::Measurement::GpuQueryRing<Rhi::Timestamps>;

// Compatibility with the fixed-width callback used by the separate QA
// sweep. Its indices are private to that sweep, never driver names.
struct GlBenchmarkTimestamps {
    static bool supported();
    static unsigned counter_bits();
    static void create(std::uint32_t* ids, std::size_t count);
    static void destroy(const std::uint32_t* ids, std::size_t count);
    static void stamp(std::uint32_t id);
    static std::uint64_t result(std::uint32_t id);
};

} // namespace Luminumbra::Rendering
