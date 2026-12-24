#pragma once

#include "../RenderResourceHandles.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {
struct AsyncReadbackRingTestPeer;
}

namespace Luminumbra::Rendering::Rhi {
class ReadbackSlots;

// Render-thread staging storage. A busy ring skips a submission. Consumers
// keep their last completed result, never feeding it into simulation.
class AsyncReadbackRing {
public:
    AsyncReadbackRing();
    ~AsyncReadbackRing();

    AsyncReadbackRing(const AsyncReadbackRing&) = delete;
    AsyncReadbackRing& operator=(const AsyncReadbackRing&) = delete;

    // Idempotent lazy allocation of `num_slots` readback slots of `slot_bytes`
    // each (persistent-mapped for read). Safe to call every frame; allocates only
    // on the first call (or after shutdown, or if the requested geometry grows).
    // `num_slots` is clamped to >= 2 (triple-buffer default keeps a free slot for
    // begin while two are in flight). Returns false if GPU allocation failed.
    bool ensure(std::size_t slot_bytes, int num_slots = 3);
    bool initialized() const {
        return m_initialized;
    }
    void shutdown();

    // Begin a readback into the next slot in round-robin order. Returns false if
    // that slot's previous copy is still in flight (its fence has not signalled)
    // -- the caller then skips this frame's submit and keeps its last consumed
    // result (stale-safe). On true, issue copy_region(s) then submit.
    bool begin();

    // GPU->GPU copy of [src_offset, src_offset + num_bytes) from `src_buffer` into
    // the current slot at `dst_offset`. Must be between begin and submit.
    // The source is borrowed for the copy. Invalid regions invalidate the submission.
    bool copy_region(BufferHandle src_buffer,
                     std::ptrdiff_t src_offset,
                     std::ptrdiff_t dst_offset,
                     std::size_t num_bytes);

    // Fence the current slot's copies and advance the cursor. Returns immediately
    // -- never waits on the GPU. The optional opaque tag is returned with the
    // exact completed payload; it is not the ring's internal sequence number.
    void submit(std::uint64_t user_tag = 0);

    // Non-blocking, NON-DESTRUCTIVE readiness check: polls every
    // in-flight fence with a ZERO timeout and returns true iff a result newer than
    // the last consumed one is now available. Does NOT advance the consume cursor,
    // so a true here means the next consume will deliver. Never blocks.
    bool poll();

    // Non-blocking poll. Polls every in-flight fence with a ZERO
    // timeout; if a slot newer than the last one returned has completed, sets
    // *out_ptr / *out_bytes to its mapped payload and returns true. Otherwise
    // returns false ("no new completed result yet") -- an ordinary, non-blocking
    // state. The pointer stays valid until that slot is reused (`num_slots`
    // submits later); copy what you need out promptly. When supplied, out_tag
    // receives the opaque tag submitted with that exact payload.
    bool consume(const void** out_ptr, std::size_t* out_bytes, std::uint64_t* out_tag = nullptr);

    // Observe the most recently consumed payload without polling, waiting or
    // advancing the ring. A stale result or a timed-out submission cannot match.
    bool consumed(std::uint64_t tag, std::size_t bytes) const;

    int depth() const {
        return m_num_slots;
    }
    std::size_t slot_bytes() const {
        return m_slot_bytes;
    }

private:
    friend struct Rendering::AsyncReadbackRingTestPeer;
    struct Slot;
    BufferHandle slot_buffer(std::size_t index) const;

    bool reclaim(std::size_t index);
    bool allocate(std::size_t slot_bytes, int num_slots);
    void free_slots();
    // Polls fences (non-blocking) and returns the newest completed slot index
    // newer than the last consumed, or -1. Shared by poll + consume.
    int scan_newest();

    std::vector<Slot> m_slots;
    std::unique_ptr<ReadbackSlots> m_device; // Null on OpenGL.
    std::size_t m_slot_bytes = 0;
    int m_num_slots = 0;
    int m_cursor = 0;             // next slot begin() targets
    int m_open_slot = -1;         // slot currently between begin()/submit()
    std::uint64_t m_next_seq = 1; // monotonic submit counter
    std::uint64_t m_last_consumed_seq = 0;
    bool m_initialized = false;
};

} // namespace Luminumbra::Rendering::Rhi
