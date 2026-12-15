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
    static unsigned counter_bits();
    static void create(Query* queries, std::size_t count);
    static void destroy(const Query* queries, std::size_t count);
    static void label(Query query, const std::string& name);
    static void stamp(Query query);
    static bool available(Query query);
    static u64 result(Query query);
};

} // namespace Luminumbra::Rendering::Rhi
