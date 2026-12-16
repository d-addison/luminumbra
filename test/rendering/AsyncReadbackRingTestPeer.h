#pragma once

#include "luminumbra_client/rendering/AsyncReadbackRing.h"

#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"
#include <vector>

namespace Luminumbra::Rendering {

// Test-only access to the GL buffers a ring owns. GL does not promise that names are
// allocated in increasing order, so tests that inspect GL state (object labels) must
// ask the ring for its own handles instead of scanning a numeric range. Production
// code must not use this; the ring owns the buffers.
struct AsyncReadbackRingTestPeer {
    // The GL buffer names backing the slots, in slot order.
    static std::vector<unsigned int> SlotBufferNames(const AsyncReadbackRing& ring) {
        std::vector<unsigned int> names;
        for (int i = 0; i < ring.depth(); ++i) {
            names.push_back(Rhi::Gl::buffer_name(ring.slot_buffer(static_cast<std::size_t>(i))));
        }
        return names;
    }
};

} // namespace Luminumbra::Rendering
