#include "../AsyncReadbackRing.h"
#include "../GraphicsDevice.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"

#include <algorithm>
#include <limits>

namespace Luminumbra::Rendering::Rhi {

namespace {
// Persistent + coherent so the CPU sees the GPU's copy once the fence signals,
// with no explicit flush/map per frame (mirrors the proven write-side ring in
// RenderPipeline.cpp / FoliagePass.cpp, with READ instead of WRITE).
constexpr GLbitfield kReadbackFlags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

} // namespace

struct AsyncReadbackRing::Slot {
    BufferHandle buffer;
    const void* mapped = nullptr;
    GLsync fence = nullptr;
    std::size_t payload_bytes = 0;
    std::uint64_t seq = 0;
    std::uint64_t user_tag = 0;
    bool valid = false;
    bool completed = false;

    bool reclaim() {
        if (!fence)
            return seq == 0 || completed; // Missing fence quarantines a submitted copy.
        const auto status = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
            return false;
        glDeleteSync(fence);
        fence = nullptr;
        completed = true;
        return true;
    }
};

AsyncReadbackRing::AsyncReadbackRing() = default;

bool AsyncReadbackRing::reclaim(std::size_t index) {
    auto& slot = m_slots[index];
    if (!m_device || slot.seq == 0 || slot.completed)
        return slot.reclaim();
    slot.mapped = m_device->finished(index);
    slot.completed = slot.mapped != nullptr;
    return slot.completed;
}

BufferHandle AsyncReadbackRing::slot_buffer(std::size_t index) const {
    return m_slots.at(index).buffer;
}

bool AsyncReadbackRing::consumed(std::uint64_t tag, std::size_t bytes) const {
    for (const auto& slot : m_slots) {
        if (slot.valid && slot.completed && slot.seq == m_last_consumed_seq &&
            slot.user_tag == tag && slot.payload_bytes == bytes)
            return true;
    }
    return false;
}

AsyncReadbackRing::~AsyncReadbackRing() {
    shutdown();
}

bool AsyncReadbackRing::allocate(std::size_t slot_bytes, int num_slots) {
    free_slots();
    m_slots.assign(static_cast<std::size_t>(num_slots), Slot{});
    auto& device = current_device();
    const bool opengl = device.capabilities().backend == Backend::Gl;
    if (!opengl) {
        m_device = device.create_readback(slot_bytes, m_slots.size());
        if (!m_device) {
            free_slots();
            return false;
        }
    }
    for (auto& slot : m_slots) {
        if (!opengl)
            break;
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        if (!buffer) {
            free_slots();
            return false;
        }
        slot.buffer = Gl::frame_buffers().insert_buffer(buffer, slot_bytes);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        Gl::label_gl_object(GL_BUFFER, buffer, "async_readback_ring.slot.ssbo");
        glBufferStorage(
            GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(slot_bytes), nullptr, kReadbackFlags);
        slot.mapped = glMapBufferRange(
            GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(slot_bytes), kReadbackFlags);
        if (slot.mapped == nullptr) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            free_slots();
            return false;
        }
    }
    if (opengl)
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    m_slot_bytes = slot_bytes;
    m_num_slots = num_slots;
    m_cursor = 0;
    m_open_slot = -1;
    m_next_seq = 1;
    m_last_consumed_seq = 0;
    m_initialized = true;
    return true;
}

void AsyncReadbackRing::free_slots() {
    for (auto& slot : m_slots) {
        if (slot.fence)
            glDeleteSync(slot.fence);
        if (!m_device)
            Gl::release_buffer(slot.buffer);
    }
    m_device.reset();
    m_slots.clear();
    m_initialized = false;
    m_open_slot = -1;
    m_num_slots = 0;
    m_slot_bytes = 0;
}

bool AsyncReadbackRing::ensure(std::size_t slot_bytes, int num_slots) {
    if (!slot_bytes ||
        slot_bytes > static_cast<std::size_t>((std::numeric_limits<GLsizeiptr>::max)()))
        return false;
    num_slots = std::max(2, num_slots);
    if (m_initialized && slot_bytes <= m_slot_bytes && num_slots <= m_num_slots) {
        return true;
    }
    // (Re)allocate when first used or when the requested geometry grows.
    return allocate(std::max(slot_bytes, m_slot_bytes), std::max(num_slots, m_num_slots));
}

void AsyncReadbackRing::shutdown() {
    free_slots();
}

bool AsyncReadbackRing::begin() {
    if (!m_initialized || m_open_slot >= 0) {
        return false;
    }
    Slot& slot = m_slots[static_cast<std::size_t>(m_cursor)];
    if (!reclaim(static_cast<std::size_t>(m_cursor)))
        return false;
    slot.completed = false;
    slot.valid = true;
    slot.payload_bytes = 0;
    m_open_slot = m_cursor;
    return true;
}

bool AsyncReadbackRing::copy_region(BufferHandle src_buffer,
                                    std::ptrdiff_t src_offset,
                                    std::ptrdiff_t dst_offset,
                                    std::size_t num_bytes) {
    if (m_open_slot < 0)
        return false;
    Slot& slot = m_slots[static_cast<std::size_t>(m_open_slot)];
    if (m_device) {
        const auto from = static_cast<std::size_t>(src_offset);
        const auto to = static_cast<std::size_t>(dst_offset);
        slot.valid =
            slot.valid && src_offset >= 0 && dst_offset >= 0 && num_bytes && to <= m_slot_bytes &&
            num_bytes <= m_slot_bytes - to &&
            m_device->copy(static_cast<std::size_t>(m_open_slot), src_buffer, from, to, num_bytes);
        if (slot.valid)
            slot.payload_bytes = std::max(slot.payload_bytes, to + num_bytes);
        return slot.valid;
    }
    const auto* source = Gl::frame_buffers().find(src_buffer);
    const auto target = Gl::buffer_name(slot.buffer);
    const auto src = static_cast<std::size_t>(src_offset);
    const auto dst = static_cast<std::size_t>(dst_offset);
    if (!slot.valid || !source || !target || src_offset < 0 || dst_offset < 0 || !num_bytes ||
        src > source->buffer_bytes || num_bytes > source->buffer_bytes - src ||
        dst > m_slot_bytes || num_bytes > m_slot_bytes - dst) {
        slot.valid = false;
        return false;
    }
    glBindBuffer(GL_COPY_READ_BUFFER, source->object);
    glBindBuffer(GL_COPY_WRITE_BUFFER, target);
    glCopyBufferSubData(GL_COPY_READ_BUFFER,
                        GL_COPY_WRITE_BUFFER,
                        static_cast<GLintptr>(src_offset),
                        static_cast<GLintptr>(dst_offset),
                        static_cast<GLsizeiptr>(num_bytes));
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    slot.payload_bytes = std::max(slot.payload_bytes, dst + num_bytes);
    return true;
}

void AsyncReadbackRing::submit(std::uint64_t user_tag) {
    if (m_open_slot < 0) {
        return;
    }
    Slot& slot = m_slots[static_cast<std::size_t>(m_open_slot)];
    if (m_device) {
        m_device->submit(static_cast<std::size_t>(m_open_slot));
    } else {
        // Ensure the copies are ordered before the fence's commands, then fence.
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        slot.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    slot.seq = m_next_seq++;
    slot.user_tag = user_tag;
    slot.completed = false;
    m_open_slot = -1;
    m_cursor = (m_cursor + 1) % m_num_slots;
}

int AsyncReadbackRing::scan_newest() {
    // Poll every in-flight fence (zero timeout = non-blocking); promote signalled
    // ones to completed. Return the index of the newest completed slot that is
    // newer than the last consumed, or -1. Does NOT advance the consume cursor.
    int best = -1;
    std::uint64_t best_seq = m_last_consumed_seq;
    for (int i = 0; i < m_num_slots; ++i) {
        Slot& slot = m_slots[static_cast<std::size_t>(i)];
        if (slot.fence || m_device)
            reclaim(static_cast<std::size_t>(i));
        if (slot.valid && slot.completed && slot.payload_bytes && slot.seq > best_seq) {
            best = i;
            best_seq = slot.seq;
        }
    }
    return best;
}

bool AsyncReadbackRing::poll() {
    if (!m_initialized) {
        return false;
    }
    return scan_newest() >= 0;
}

bool AsyncReadbackRing::consume(const void** out_ptr,
                                std::size_t* out_bytes,
                                std::uint64_t* out_tag) {
    if (!m_initialized) {
        return false;
    }
    const int best = scan_newest();
    if (best < 0) {
        return false; // no completed result newer than the last consumed
    }
    Slot& slot = m_slots[static_cast<std::size_t>(best)];
    m_last_consumed_seq = slot.seq;
    if (out_ptr != nullptr) {
        *out_ptr = slot.mapped;
    }
    if (out_bytes != nullptr) {
        *out_bytes = slot.payload_bytes;
    }
    if (out_tag != nullptr) {
        *out_tag = slot.user_tag;
    }
    return true;
}

} // namespace Luminumbra::Rendering::Rhi
