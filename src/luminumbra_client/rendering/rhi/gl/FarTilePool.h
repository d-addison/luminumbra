#pragma once

#include "../../FarVolumeTilePool.h"
#include "../../PerfLeverEnvironment.h"
#include "FarVolumeGlBackend.h"
#include <cstring>
#include <glad/glad.h>

namespace Luminumbra::Rendering {
// Bounds the drain against a lost context that keeps reporting an error.
inline constexpr unsigned kMaxDrainedGlErrors = 8;

struct FarVolumeGlDriver::TilePool {
    GLuint vertex_buffer = 0, index_buffer = 0, vao = 0;
    // A released tile may still be in flight. Only CPU-write virgin bytes.
    // On reuse, GL orders SubData against prior draws without a client wait,
    // fence per tile, or a deferred release queue. Each store tracks its own end.
    struct GeometryStore {
        std::byte* mapped = nullptr;
        std::uint64_t written_end = 0;

        bool Create(GLuint buffer, std::uint64_t bytes) noexcept {
            const auto size = static_cast<GLsizeiptr>(bytes);
            constexpr GLbitfield flags =
                GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            // The same geometry feeds vertex fetch and fragment SSBO reads for
            // many frames. Keep coherent mapping as an independent comparison.
            const bool persistent = !PerformanceLevers().Enabled(PerfLever::FarUnmappedGeometry) &&
                                    glMapNamedBufferRange && glUnmapNamedBuffer;
            glNamedBufferStorage(
                buffer, size, nullptr, GL_DYNAMIC_STORAGE_BIT | (persistent ? flags : 0u));
            GLint64 actual = 0;
            glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &actual);
            if (actual != size)
                return false;
            if (persistent)
                mapped = static_cast<std::byte*>(glMapNamedBufferRange(buffer, 0, size, flags));
            return !persistent || mapped;
        }

        void Upload(GLuint buffer, FarTileRange range, const void* data) noexcept {
            if (mapped && range.offset >= written_end) {
                std::memcpy(mapped + range.offset, data, static_cast<std::size_t>(range.bytes));
            } else {
                glNamedBufferSubData(buffer,
                                     static_cast<GLintptr>(range.offset),
                                     static_cast<GLsizeiptr>(range.bytes),
                                     data);
            }
            written_end = std::max(written_end, range.offset + range.bytes);
        }
    } vertex_store, index_store;
    // OpenGL's tightly packed 20-byte DrawElementsIndirectCommand layout.
    struct DrawElementsIndirectCommand {
        std::uint32_t count = 0, instance_count = 1, first_index = 0;
        std::int32_t base_vertex = 0;
        std::uint32_t base_instance = 0;
    };
    static_assert(sizeof(DrawElementsIndirectCommand) == 20);
    GLuint record_buffer = 0, instance_index_buffer = 0, command_buffer = 0;
    // Fixed storage for at most the shared far draw bound; never grows per frame.
    std::array<FarDrawRecord, kFarDrawRecordCapacity> records{};
    std::array<DrawElementsIndirectCommand, kFarDrawRecordCapacity> commands{};
    std::size_t staged_count = 0, uploaded_count = 0;
    std::size_t command_count = 0, uploaded_commands = 0;
    // Prefixes for which the CPU mirrors still match the GL stores. Invalidate
    // at the first edit, even if staging is abandoned or an upload fails.
    std::size_t resident_records = 0, resident_commands = 0;
    bool staging = false;
    FarTileRangeAllocator vertices, indices;
    const std::uint64_t vertex_granule, index_granule;

    TilePool(const FarVolumeGlPoolConfig& config, std::uint64_t alignment)
        : vertices(config.vertex_pool_bytes,
                   FarTilePoolGranule(sizeof(FarTileVertex), alignment),
                   config.max_tiles)
        , indices(config.index_pool_bytes,
                  FarTilePoolGranule(sizeof(std::uint32_t), alignment),
                  config.max_tiles)
        , vertex_granule(FarTilePoolGranule(sizeof(FarTileVertex), alignment))
        , index_granule(FarTilePoolGranule(sizeof(std::uint32_t), alignment)) {}

    void DeleteRecordObjects() noexcept {
        if (command_buffer) {
            glDeleteBuffers(1, &command_buffer);
            command_buffer = 0;
        }
        if (record_buffer) {
            glDeleteBuffers(1, &record_buffer);
            record_buffer = 0;
        }
        if (instance_index_buffer) {
            glDeleteBuffers(1, &instance_index_buffer);
            instance_index_buffer = 0;
        }
    }
    void DeleteObjects() noexcept {
        DeleteRecordObjects();
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (vertex_store.mapped)
            glUnmapNamedBuffer(vertex_buffer);
        if (index_store.mapped)
            glUnmapNamedBuffer(index_buffer);
        if (vertex_buffer)
            glDeleteBuffers(1, &vertex_buffer);
        if (index_buffer)
            glDeleteBuffers(1, &index_buffer);
    }
};

} // namespace Luminumbra::Rendering
