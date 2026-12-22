#pragma once

#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {

// Submission counts are current. Completed GPU counts are qualified by
// their source frame so a missed asynchronous copy never appears as zero.
struct CullCounters {
    std::uint32_t visible = 0;
    std::uint32_t frustum = 0;
    std::uint32_t tested = 0;
    std::uint32_t occluded = 0;
};
struct InstanceSubmissionStats {
    std::size_t candidates = 0;
    std::size_t indirect_calls = 0;
    std::size_t direct_calls = 0;
    bool has_readback = false;
    std::uint64_t source_frame = 0;
    CullCounters completed{};
};

} // namespace Luminumbra::Rendering
