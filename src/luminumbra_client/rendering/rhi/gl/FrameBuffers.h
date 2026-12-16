#pragma once

#include "ResourceTable.h"
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {

// Immediate context-thread buffer registry. Commands resolve handles before
// touching bindings. A legacy pass lends storage only for the duration of a
// copy, even when a later allocation reuses the same native name.
inline ResourceTable& frame_buffers() {
    static thread_local ResourceTable buffers;
    return buffers;
}

inline GLuint buffer_name(BufferHandle handle) {
    const auto* slot = frame_buffers().find(handle);
    return slot ? slot->object : 0;
}

class BorrowedBuffer {
public:
    BorrowedBuffer(GLuint name, std::size_t bytes)
        : m_handle(frame_buffers().insert_buffer(name, bytes)) {}
    ~BorrowedBuffer() {
        if (m_handle)
            frame_buffers().retire(m_handle);
    }
    BorrowedBuffer(const BorrowedBuffer&) = delete;
    BorrowedBuffer& operator=(const BorrowedBuffer&) = delete;

    BufferHandle handle() const {
        return m_handle;
    }

private:
    BufferHandle m_handle;
};

// Owners retire the generation before releasing storage. GL retains references
// held by queued commands, including copies whose completion fence was lost.
inline void release_buffer(BufferHandle handle) {
    if (const auto name = buffer_name(handle)) {
        frame_buffers().retire(handle);
        glDeleteBuffers(1, &name);
    }
}

} // namespace Luminumbra::Rendering::Rhi::Gl
