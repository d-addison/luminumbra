#pragma once

#include "luminumbra_client/rendering/AsyncReadbackRing.h"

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
        names.reserve(ring.m_slots.size());
        for (const auto& slot : ring.m_slots) {
            names.push_back(slot.ssbo);
        }
        return names;
    }
};

} // namespace Luminumbra::Rendering
