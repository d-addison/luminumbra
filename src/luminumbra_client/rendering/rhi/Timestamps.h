#pragma once

#include "../RenderResourceHandles.h"

#include <cstddef>
#include <string>

namespace Luminumbra::Rendering::Rhi {

// One render queue. Stamps use the device counter width and nanosecond units.
// The ring owns the handles. A successful poll caches a value until the next
// stamp or retirement. result() only observes that value, never the device.
struct Timestamps {
    using Query = TimestampHandle;
    static bool supported();
    // Software drivers may expose working timestamps for CPU rasterization.
    static bool software_renderer();
    static unsigned counter_bits();
    static void create(Query* queries, std::size_t count);
    static void destroy(const Query* queries, std::size_t count);
    static void label(Query query, const std::string& name);
    static void stamp(Query query);
    static void flush();
    static bool available(Query query);
    // Both stamps resolved. Polls only `later`: same-queue timestamps resolve
    // in order, so `earlier` is read without its own availability poll.
    static bool pair_available(Query earlier, Query later);
    static u64 result(Query query);
};

} // namespace Luminumbra::Rendering::Rhi
