#include "FarVolumeGlBackend.h"
#include "DiagnosticDrawTable.h"
#include "FarVolumeTilePool.h"
#include "FarWorldSelection.h"
#include "GBufferTargets.h"
#include "PerfLeverEnvironment.h"
#include "passes/PassGlHelpers.h"
#include "rendering/AttributedGl.h"

#include <glad/glad.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
FarWorldDiagnosticDraw*& ActiveDiagnosticDraw() {
    static thread_local FarWorldDiagnosticDraw* draw = nullptr;
    return draw;
}

// g_buffer.frag reads the same VBO through a scalar std430 array.
static_assert(sizeof(FarTileVertex) == 3 * sizeof(std::uint32_t));
static_assert(offsetof(FarTileVertex, position) == 0);
static_assert(sizeof(Vec3) == 3 * sizeof(float));
static_assert(std::is_same_v<GLuint, std::uint32_t>);
static_assert(std::numeric_limits<GLsizeiptr>::max() == std::numeric_limits<std::intptr_t>::max());
static_assert(std::numeric_limits<GLsizei>::max() == std::numeric_limits<std::int32_t>::max());
static_assert(std::numeric_limits<GLint64>::max() == std::numeric_limits<std::int64_t>::max());

// Bounds the unbind drain against a lost context that keeps reporting an error.
constexpr unsigned kMaxDrainedGlErrors = 8;

GLenum Target(FarVolumeBufferKind kind) noexcept {
    return kind == FarVolumeBufferKind::Vertex ? GL_ARRAY_BUFFER : GL_ELEMENT_ARRAY_BUFFER;
}
bool FunctionsLoaded() noexcept {
    return glGetError && glGetIntegerv && glGenVertexArrays && glGenBuffers &&
           glDeleteVertexArrays && glDeleteBuffers && glBindVertexArray && glBindBuffer &&
           glBufferData && glGetBufferParameteri64v && glVertexAttribPointer &&
           glVertexAttribIPointer && glEnableVertexAttribArray && glDrawElements;
}
FarVolumeGlPoolConfig SelectPool(FarVolumeGlPoolConfig config) noexcept {
    if (!PerformanceLevers().Enabled(PerfLever::FarPoolSplit) &&
        config.vertex_pool_bytes == kFarVolumeVertexPoolBytes &&
        config.index_pool_bytes == kFarVolumeIndexPoolBytes) {
        config.vertex_pool_bytes = 64 * 1024 * 1024;
        config.index_pool_bytes = 32 * 1024 * 1024;
    }
    return config;
}
bool PoolFunctionsLoaded() noexcept {
    return glCreateBuffers && glNamedBufferStorage && glNamedBufferSubData &&
           glGetNamedBufferParameteri64v && glCreateVertexArrays && glVertexArrayVertexBuffer &&
           glVertexArrayElementBuffer && glVertexArrayAttribFormat && glVertexArrayAttribIFormat &&
           glVertexArrayAttribBinding && glEnableVertexArrayAttrib && glBindBufferRange &&
           glDrawElementsBaseVertex;
}

// Only standalone draws outside a renderer-owned pass have to discover and
// restore arbitrary caller bindings. Both storage layouts share this snapshot.
struct StandaloneTileBindings {
    struct Binding {
        GLint buffer = 0;
        GLint64 start = 0, size = 0;
    };
    GLint generic = 0;
    std::array<Binding, 2> saved{};

    StandaloneTileBindings() noexcept {
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        for (GLuint i = 0; i < saved.size(); ++i) {
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5 + i, &saved[i].buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 5 + i, &saved[i].start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 5 + i, &saved[i].size);
        }
    }

    void Restore() const noexcept {
        for (GLuint i = 0; i < saved.size(); ++i) {
            if (saved[i].buffer && saved[i].size > 0)
                glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                                  5 + i,
                                  static_cast<GLuint>(saved[i].buffer),
                                  static_cast<GLintptr>(saved[i].start),
                                  static_cast<GLsizeiptr>(saved[i].size));
            else
                glBindBufferBase(
                    GL_SHADER_STORAGE_BUFFER, 5 + i, static_cast<GLuint>(saved[i].buffer));
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(generic));
    }
};
} // namespace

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

FarVolumeGlDriver::FarVolumeGlDriver(const FarVolumeGlPoolConfig& config) noexcept
    : pool_config_(SelectPool(config))
    , context_(glfwGetCurrentContext())
    , owner_(std::this_thread::get_id()) {}

FarVolumeGlDriver::~FarVolumeGlDriver() noexcept {
    if (pool_) {
        if (pool_->vertices.live_count() || pool_->indices.live_count())
            std::terminate();
        if (ValidContext())
            pool_->DeleteObjects();
    }
    ReleaseLiveOwnership();
}

bool FarVolumeGlDriver::CreatePool() noexcept {
    pool_failed_ = true;
    if (!PoolFunctionsLoaded() || !pool_config_.max_tiles ||
        pool_config_.vertex_pool_bytes >
            static_cast<std::uint64_t>(std::numeric_limits<GLsizeiptr>::max()) ||
        pool_config_.index_pool_bytes >
            static_cast<std::uint64_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    std::unique_ptr<TilePool> created;
    const auto refuse = [&] {
        if (created)
            created->DeleteObjects();
        for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {}
        return false;
    };
    GLint alignment = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
    if (HasError() || alignment <= 0 || alignment > 256)
        return refuse();
    try {
        created = std::make_unique<TilePool>(pool_config_, static_cast<std::uint64_t>(alignment));
    } catch (...) {
        return refuse();
    }
    const auto vertex_capacity = created->vertices.capacity_bytes();
    const auto index_capacity = created->indices.capacity_bytes();
    if (!vertex_capacity || !index_capacity)
        return refuse();
    glCreateBuffers(1, &created->vertex_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created->vertex_buffer, "far_volume_gl_backend.created.vertex_buffer");
    glCreateBuffers(1, &created->index_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created->index_buffer, "far_volume_gl_backend.created.index_buffer");
    if (HasError() || !created->vertex_buffer || !created->index_buffer)
        return refuse();
    if (!created->vertex_store.Create(created->vertex_buffer, vertex_capacity) ||
        !created->index_store.Create(created->index_buffer, index_capacity) || HasError())
        return refuse();
    glCreateVertexArrays(1, &created->vao);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_VERTEX_ARRAY, created->vao, "far_volume_gl_backend.created.vao");
    if (HasError() || !created->vao)
        return refuse();
    glVertexArrayVertexBuffer(
        created->vao, 0, created->vertex_buffer, 0, static_cast<GLsizei>(sizeof(FarTileVertex)));
    glVertexArrayElementBuffer(created->vao, created->index_buffer);
    glVertexArrayAttribFormat(created->vao,
                              0,
                              3,
                              GL_UNSIGNED_SHORT,
                              GL_FALSE,
                              static_cast<GLuint>(offsetof(FarTileVertex, position)));
    glVertexArrayAttribFormat(
        created->vao, 1, 2, GL_BYTE, GL_TRUE, static_cast<GLuint>(offsetof(FarTileVertex, normal)));
    glVertexArrayAttribIFormat(created->vao,
                               2,
                               1,
                               GL_UNSIGNED_INT,
                               static_cast<GLuint>(offsetof(FarTileVertex, material)));
    for (GLuint attribute = 0; attribute < 3; ++attribute) {
        glVertexArrayAttribBinding(created->vao, attribute, 0);
        glEnableVertexArrayAttrib(created->vao, attribute);
    }
    if (HasError())
        return refuse();
    CreateFarDrawRecords(*created);
    pool_ = std::move(created);
    pool_failed_ = false;
    return true;
}

void FarVolumeGlDriver::CreateFarDrawRecords(TilePool& created) noexcept {
    // Failure disables only this optional route; ordinary pooled draws survive.
    if (!pool_config_.allow_base_instance || !glDrawElementsInstancedBaseVertexBaseInstance ||
        !glVertexArrayBindingDivisor || !glBindBufferBase || !glMultiDrawElementsIndirect ||
        (!GLAD_GL_VERSION_4_3 &&
         glfwExtensionSupported("GL_ARB_multi_draw_indirect") != GLFW_TRUE)) {
        return;
    }
    static_assert(kFarDrawRecordCapacity <= std::numeric_limits<std::uint32_t>::max());
    static_assert(kFarDrawRecordCapacity <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      sizeof(FarDrawRecord));
    constexpr auto record_bytes =
        static_cast<GLsizeiptr>(kFarDrawRecordCapacity * sizeof(FarDrawRecord));
    static_assert(kFarDrawRecordCapacity <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      sizeof(TilePool::DrawElementsIndirectCommand));
    constexpr auto command_bytes = static_cast<GLsizeiptr>(
        kFarDrawRecordCapacity * sizeof(TilePool::DrawElementsIndirectCommand));
    constexpr auto instance_bytes =
        static_cast<GLsizeiptr>(kFarDrawRecordCapacity * sizeof(std::uint32_t));
    std::array<std::uint32_t, kFarDrawRecordCapacity> indices{};
    for (std::size_t i = 0; i < indices.size(); ++i) {
        indices[i] = static_cast<std::uint32_t>(i);
    }
    const auto refuse = [&] {
        created.DeleteRecordObjects();
        for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {}
    };
    glCreateBuffers(1, &created.record_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.record_buffer, "far_volume_gl_backend.created.record_buffer");
    glCreateBuffers(1, &created.instance_index_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.instance_index_buffer, "far_volume_gl_backend.created.instance_indices");
    glCreateBuffers(1, &created.command_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.command_buffer, "far_volume_gl_backend.created.command_buffer");
    if (HasError() || !created.record_buffer || !created.instance_index_buffer ||
        !created.command_buffer) {
        refuse();
        return;
    }
    glNamedBufferStorage(created.record_buffer, record_bytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
    glNamedBufferStorage(created.instance_index_buffer, instance_bytes, indices.data(), 0);
    glNamedBufferStorage(created.command_buffer, command_bytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
    GLint64 record_size = 0, instance_size = 0, command_size = 0;
    glGetNamedBufferParameteri64v(created.command_buffer, GL_BUFFER_SIZE, &command_size);
    glGetNamedBufferParameteri64v(created.record_buffer, GL_BUFFER_SIZE, &record_size);
    glGetNamedBufferParameteri64v(created.instance_index_buffer, GL_BUFFER_SIZE, &instance_size);
    if (HasError() || record_size != record_bytes || instance_size != instance_bytes ||
        command_size != command_bytes) {
        refuse();
        return;
    }
    constexpr GLuint binding = 1;
    glVertexArrayVertexBuffer(
        created.vao, binding, created.instance_index_buffer, 0, sizeof(std::uint32_t));
    glVertexArrayAttribIFormat(created.vao, kFarDrawRecordAttribute, 1, GL_UNSIGNED_INT, 0);
    glVertexArrayAttribBinding(created.vao, kFarDrawRecordAttribute, binding);
    glVertexArrayBindingDivisor(created.vao, binding, 1);
    glEnableVertexArrayAttrib(created.vao, kFarDrawRecordAttribute);
    if (HasError()) {
        refuse();
    }
}

bool FarVolumeGlDriver::FarDrawRecordsAvailable() const noexcept {
    return ValidContext() && pool_ && pool_->record_buffer && pool_->instance_index_buffer &&
           pool_->command_buffer;
}

bool FarVolumeGlDriver::BeginFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || GBufferDiagnosticCapture::Current()) {
        return false;
    }
    pool_->command_count = 0;
    pool_->uploaded_commands = 0;
    pool_->staged_count = 0;
    pool_->uploaded_count = 0;
    if (!PerformanceLevers().Enabled(PerfLever::FarCommandReuse))
        pool_->resident_records = pool_->resident_commands = 0;
    pool_->staging = true;
    return true;
}

bool FarVolumeGlDriver::AppendFarDrawRecord(const FarVolumePoolSlot& slot,
                                            const FarDrawRecordValues& values,
                                            std::int32_t index_count,
                                            std::uint32_t& record_index) noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging ||
        pool_->staged_count == kFarDrawRecordCapacity || !ValidPoolSlot(slot, index_count) ||
        slot.vertex_offset / sizeof(std::uint32_t) > std::numeric_limits<std::uint32_t>::max() ||
        slot.index_offset / sizeof(std::uint32_t) > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    const FarDrawRecord record{
        .relative_origin = values.relative_origin,
        .arrival_eligible = values.arrival_eligible,
        .world_origin = values.world_origin,
        .vertex_word_base = static_cast<std::uint32_t>(slot.vertex_offset / sizeof(std::uint32_t)),
        .origin_chunk = values.origin_chunk,
        .index_base = static_cast<std::uint32_t>(slot.index_offset / sizeof(std::uint32_t)),
        .origin_remainder = values.origin_remainder,
        .reserved = 0,
        .child_local_y_spans = values.child_local_y_spans,
        .tier_values = values.tier_values};
    const auto index = static_cast<std::uint32_t>(pool_->staged_count);
    // Compare exact std430 bytes (including signed zero). Camera motion can
    // change every origin while the ordered index ranges stay identical.
    if (index >= pool_->resident_records ||
        std::memcmp(&pool_->records[index], &record, sizeof(record)) != 0) {
        pool_->resident_records = std::min(pool_->resident_records, pool_->staged_count);
        pool_->records[index] = record;
    }
    auto& command = pool_->commands[index];
    const auto count = static_cast<std::uint32_t>(index_count);
    if (index >= pool_->resident_commands || command.count != count ||
        command.first_index != record.index_base || command.base_vertex != slot.base_vertex) {
        pool_->resident_commands = std::min(pool_->resident_commands, pool_->staged_count);
        command = {.count = count,
                   .instance_count = 1,
                   .first_index = record.index_base,
                   .base_vertex = slot.base_vertex,
                   .base_instance = index};
    }
    ++pool_->staged_count;
    pool_->command_count = pool_->staged_count;
    pool_->uploaded_count = 0;
    pool_->uploaded_commands = 0;
    record_index = index;
    return true;
}

bool FarVolumeGlDriver::UploadFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging ||
        (pool_->command_count != 0 && pool_->command_count != pool_->staged_count)) {
        return false;
    }
    pool_->uploaded_count = 0;
    pool_->uploaded_commands = 0;
    if (HasError()) {
        return false;
    }
    if (pool_->staged_count > pool_->resident_records) {
        glNamedBufferSubData(pool_->record_buffer,
                             0,
                             static_cast<GLsizeiptr>(pool_->staged_count * sizeof(FarDrawRecord)),
                             pool_->records.data());
    }
    if (pool_->command_count > pool_->resident_commands) {
        glNamedBufferSubData(pool_->command_buffer,
                             0,
                             static_cast<GLsizeiptr>(pool_->command_count *
                                                     sizeof(TilePool::DrawElementsIndirectCommand)),
                             pool_->commands.data());
    }
    if (HasError()) {
        return false;
    }
    pool_->resident_records = pool_->staged_count;
    pool_->resident_commands = pool_->command_count;
    pool_->uploaded_count = pool_->staged_count;
    pool_->uploaded_commands = pool_->command_count;
    return true;
}

bool FarVolumeGlDriver::BindFarDrawRecordPass() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || record_pass_bound_ ||
        pool_->uploaded_count == 0 || GBufferDiagnosticCapture::Current()) {
        return false;
    }
    auto& binding = saved_record_binding_;
    GLint64 start = 0, size = 0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, kFarDrawRecordBinding, &binding.buffer);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, kFarDrawRecordBinding, &start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, kFarDrawRecordBinding, &size);
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &saved_indirect_buffer_);
    binding.start = start;
    binding.size = size;
    record_pass_bound_ = true;
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, pool_->command_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kFarDrawRecordBinding, pool_->record_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, pool_->vertex_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, pool_->index_buffer);
    glBindVertexArray(pool_->vao);
    return true;
}

bool FarVolumeGlDriver::DrawOwnedFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || pool_->uploaded_commands == 0 ||
        pool_->uploaded_commands != pool_->staged_count || draw_since_error_read_) {
        return false;
    }
    if (HasError()) {
        return false;
    }
    AttributedGl::Submit(glMultiDrawElementsIndirect,
                         static_cast<GLenum>(GL_TRIANGLES),
                         static_cast<GLenum>(GL_UNSIGNED_INT),
                         nullptr,
                         static_cast<GLsizei>(pool_->uploaded_commands),
                         GLsizei{0});
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeGlDriver::DrawOwnedPooledTileRecord(const FarVolumePoolSlot& slot,
                                                  std::int32_t index_count,
                                                  std::uint32_t record_index) noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || record_index >= pool_->uploaded_count ||
        !ValidPoolSlot(slot, index_count)) {
        return false;
    }
    const auto& record = pool_->records[record_index];
    if (record.vertex_word_base != slot.vertex_offset / sizeof(std::uint32_t) ||
        record.index_base != slot.index_offset / sizeof(std::uint32_t)) {
        return false;
    }
    AttributedGl::Submit(
        glDrawElementsInstancedBaseVertexBaseInstance,
        static_cast<GLenum>(GL_TRIANGLES),
        static_cast<GLsizei>(index_count),
        static_cast<GLenum>(GL_UNSIGNED_INT),
        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
        GLsizei{1},
        static_cast<GLint>(slot.base_vertex),
        static_cast<GLuint>(record_index));
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeGlDriver::AcquirePooledTile(const void* vertices,
                                          std::uint64_t vertex_bytes,
                                          const void* indices,
                                          std::uint64_t index_bytes,
                                          FarVolumePoolSlot& slot) noexcept {
    if (!ValidContext() || !vertices || !indices || !vertex_bytes || !index_bytes ||
        vertex_bytes % sizeof(FarTileVertex) != 0 || index_bytes % sizeof(std::uint32_t) != 0 ||
        !pool_config_.vertex_pool_bytes || !pool_config_.index_pool_bytes || pool_failed_ ||
        (!pool_ && !CreatePool()))
        return false;
    FarTileRange vertex_range, index_range;
    if (!pool_->vertices.Allocate(vertex_bytes, vertex_range))
        return false;
    if (!pool_->indices.Allocate(index_bytes, index_range)) {
        pool_->vertices.Release(vertex_range);
        return false;
    }
    const auto base_vertex = vertex_range.offset / sizeof(FarTileVertex);
    if (base_vertex > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        pool_->vertices.Release(vertex_range);
        pool_->indices.Release(index_range);
        return false;
    }
    pool_->vertex_store.Upload(pool_->vertex_buffer, vertex_range, vertices);
    pool_->index_store.Upload(pool_->index_buffer, index_range, indices);
    if (HasError()) {
        pool_->vertices.Release(vertex_range);
        pool_->indices.Release(index_range);
        for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {}
        return false;
    }
    slot = {vertex_range.offset,
            vertex_bytes,
            index_range.offset,
            index_bytes,
            static_cast<std::int32_t>(base_vertex)};
    return true;
}

void FarVolumeGlDriver::ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept {
    if (!pool_)
        return;
    pool_->vertices.Release({slot.vertex_offset, slot.vertex_bytes});
    pool_->indices.Release({slot.index_offset, slot.index_bytes});
}

bool FarVolumeGlDriver::ValidPoolSlot(const FarVolumePoolSlot& slot,
                                      std::int32_t index_count) const noexcept {
    if (!pool_ || !slot.valid() || index_count <= 0 ||
        static_cast<std::uint64_t>(index_count) > slot.index_bytes / sizeof(std::uint32_t) ||
        slot.vertex_offset > pool_->vertices.capacity_bytes() ||
        slot.vertex_bytes > pool_->vertices.capacity_bytes() - slot.vertex_offset ||
        slot.index_offset > pool_->indices.capacity_bytes() ||
        slot.index_bytes > pool_->indices.capacity_bytes() - slot.index_offset ||
        slot.vertex_offset % pool_->vertex_granule != 0 ||
        slot.index_offset % pool_->index_granule != 0 || slot.base_vertex < 0)
        return false;
    return static_cast<std::uint64_t>(slot.base_vertex) ==
           slot.vertex_offset / sizeof(FarTileVertex);
}
bool FarVolumeGlDriver::BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept {
    if (!ValidContext() || ownership_bound_ || cells.size() > kFarWorldLiveCellLimit ||
        !glCreateBuffers || !glNamedBufferData || !glNamedBufferSubData ||
        !glGetNamedBufferParameteri64v || !glGetIntegerv || !glGetIntegeri_v ||
        !glGetInteger64i_v || !glBindBufferBase || !glBindBufferRange || !glIsEnabled ||
        !glGetBooleanv || !glGetDoublev || !glEnable || !glDisable || !glDepthFunc ||
        !glDepthMask || !glDepthRange || !glPolygonMode || !glClipControl || HasError())
        return false;
    if (!ownership_buffer_) {
        glCreateBuffers(1, &ownership_buffer_);
        Luminumbra::Rendering::PassGl::label_gl_object(
            GL_BUFFER, ownership_buffer_, "far_volume_gl_backend.ownership_buffer_");
        if (!ownership_buffer_ || HasError()) {
            ReleaseLiveOwnership();
            return false;
        }
        glNamedBufferData(ownership_buffer_,
                          static_cast<GLsizeiptr>(kFarWorldOwnershipGpuBytes),
                          nullptr,
                          GL_DYNAMIC_DRAW);
        GLint64 actual = 0;
        glGetNamedBufferParameteri64v(ownership_buffer_, GL_BUFFER_SIZE, &actual);
        if (HasError() || actual != static_cast<GLint64>(kFarWorldOwnershipGpuBytes)) {
            ReleaseLiveOwnership();
            return false;
        }
    }
    if (!cells.empty())
        glNamedBufferSubData(
            ownership_buffer_, 0, static_cast<GLsizeiptr>(cells.size_bytes()), cells.data());
    if (HasError())
        return false;
    // Binding 7 is reserved for this synchronous terrain submission. Preserve
    // the indexed range and generic target independently on every exit path.
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &saved_ssbo_);
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &saved_indexed_ssbo_);
    GLint64 start = 0, size = 0;
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 7, &start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 7, &size);
    saved_ssbo_start_ = static_cast<std::int64_t>(start);
    saved_ssbo_size_ = static_cast<std::int64_t>(size);
    if (HasError())
        return false;
    saved_clip_enabled_ = glIsEnabled(GL_CLIP_DISTANCE0) == GL_TRUE;
    saved_depth_enabled_ = glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
    GLboolean depth_mask = GL_FALSE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    saved_depth_mask_ = depth_mask == GL_TRUE;
    glGetIntegerv(GL_DEPTH_FUNC, &saved_depth_func_);
    glGetDoublev(GL_DEPTH_RANGE, saved_depth_range_);
    saved_offset_fill_ = glIsEnabled(GL_POLYGON_OFFSET_FILL) == GL_TRUE;
    saved_offset_line_ = glIsEnabled(GL_POLYGON_OFFSET_LINE) == GL_TRUE;
    saved_offset_point_ = glIsEnabled(GL_POLYGON_OFFSET_POINT) == GL_TRUE;
    glGetIntegerv(GL_CLIP_ORIGIN, &saved_clip_origin_);
    glGetIntegerv(GL_CLIP_DEPTH_MODE, &saved_clip_mode_);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao_);
    for (GLuint i = 0; i < 2; ++i) {
        auto& binding = saved_tile_bindings_[i];
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5 + i, &binding.buffer);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 5 + i, &start);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 5 + i, &size);
        binding.start = static_cast<std::int64_t>(start);
        binding.size = static_cast<std::int64_t>(size);
    }
    if (HasError())
        return false;
    ownership_bound_ = true;
    draw_since_error_read_ = false;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, ownership_buffer_);
    glEnable(GL_CLIP_DISTANCE0);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glDepthRange(0.0, 1.0);
    // Only the specified ray offset applies; inherited legacy polygon offset
    // must not add another bias to these draws.
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_POLYGON_OFFSET_LINE);
    glDisable(GL_POLYGON_OFFSET_POINT);
    if (!HasError())
        return true;
    UnbindLiveOwnership();
    return false;
}
void FarVolumeGlDriver::UnbindLiveOwnership() noexcept {
    if (!ownership_bound_)
        return;
    if (!ValidContext())
        std::terminate();
    if (saved_indexed_ssbo_ && saved_ssbo_size_ > 0)
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                          7,
                          static_cast<GLuint>(saved_indexed_ssbo_),
                          static_cast<GLintptr>(saved_ssbo_start_),
                          static_cast<GLsizeiptr>(saved_ssbo_size_));
    else
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, static_cast<GLuint>(saved_indexed_ssbo_));
    for (GLuint i = 0; i < 2; ++i) {
        const auto& binding = saved_tile_bindings_[i];
        if (binding.buffer && binding.size > 0)
            glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                              5 + i,
                              static_cast<GLuint>(binding.buffer),
                              static_cast<GLintptr>(binding.start),
                              static_cast<GLsizeiptr>(binding.size));
        else
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5 + i, static_cast<GLuint>(binding.buffer));
    }
    if (record_pass_bound_) {
        const auto& binding = saved_record_binding_;
        if (binding.buffer && binding.size > 0) {
            glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                              kFarDrawRecordBinding,
                              static_cast<GLuint>(binding.buffer),
                              static_cast<GLintptr>(binding.start),
                              static_cast<GLsizeiptr>(binding.size));
        } else {
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,
                             kFarDrawRecordBinding,
                             static_cast<GLuint>(binding.buffer));
        }
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, static_cast<GLuint>(saved_indirect_buffer_));
        record_pass_bound_ = false;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(saved_ssbo_));
    glBindVertexArray(static_cast<GLuint>(saved_vao_));
    const auto restore_enable = [](GLenum capability, bool enabled) {
        if (enabled)
            glEnable(capability);
        else
            glDisable(capability);
    };
    restore_enable(GL_CLIP_DISTANCE0, saved_clip_enabled_);
    restore_enable(GL_DEPTH_TEST, saved_depth_enabled_);
    restore_enable(GL_POLYGON_OFFSET_FILL, saved_offset_fill_);
    restore_enable(GL_POLYGON_OFFSET_LINE, saved_offset_line_);
    restore_enable(GL_POLYGON_OFFSET_POINT, saved_offset_point_);
    glDepthFunc(static_cast<GLenum>(saved_depth_func_));
    glDepthMask(saved_depth_mask_ ? GL_TRUE : GL_FALSE);
    glDepthRange(saved_depth_range_[0], saved_depth_range_[1]);
    glClipControl(static_cast<GLenum>(saved_clip_origin_), static_cast<GLenum>(saved_clip_mode_));
    ownership_bound_ = false;
    draw_since_error_read_ = false;
    // Count pending draw and restoration errors; each read clears one flag.
    // The bound prevents a lost context from keeping this drain running.
    for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {
        ++drained_errors_;
    }
    if (drained_errors_) {
        if (auto* capture = GBufferDiagnosticCapture::Current();
            capture && capture->deferred_attached())
            capture->abort();
    }
}
std::uint32_t FarVolumeGlDriver::TakeDrainedErrorCount() noexcept {
    return std::exchange(drained_errors_, 0);
}
void FarVolumeGlDriver::ReleaseLiveOwnership() noexcept {
    UnbindLiveOwnership();
    if (!ownership_buffer_)
        return;
    if (!ValidContext())
        std::terminate();
    glDeleteBuffers(1, &ownership_buffer_);
    ownership_buffer_ = 0;
}

bool FarVolumeGlDriver::ValidContext() const noexcept {
    return context_ && std::this_thread::get_id() == owner_ &&
           glfwGetCurrentContext() == context_ && FunctionsLoaded();
}
bool FarVolumeGlDriver::HasError() noexcept {
    return glGetError() != GL_NO_ERROR;
}
void FarVolumeGlDriver::GetVertexArrayBinding(std::uint32_t& name) noexcept {
    GLint binding = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &binding);
    name = static_cast<std::uint32_t>(binding);
}
void FarVolumeGlDriver::GetVertexBufferBinding(std::uint32_t& name) noexcept {
    GLint binding = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &binding);
    name = static_cast<std::uint32_t>(binding);
}
void FarVolumeGlDriver::CreateVertexArray(std::uint32_t& name) noexcept {
    glGenVertexArrays(1, &name);
}
void FarVolumeGlDriver::CreateBuffer(std::uint32_t& name) noexcept {
    glGenBuffers(1, &name);
}
void FarVolumeGlDriver::DeleteVertexArray(std::uint32_t name) noexcept {
    glDeleteVertexArrays(1, &name);
}
void FarVolumeGlDriver::DeleteBuffer(std::uint32_t name) noexcept {
    glDeleteBuffers(1, &name);
}
void FarVolumeGlDriver::BindVertexArray(std::uint32_t name) noexcept {
    glBindVertexArray(name);
}
void FarVolumeGlDriver::BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept {
    glBindBuffer(Target(kind), name);
}
void FarVolumeGlDriver::UploadBuffer(FarVolumeBufferKind kind,
                                     std::intptr_t bytes,
                                     const void* data) noexcept {
    glBufferData(Target(kind), static_cast<GLsizeiptr>(bytes), data, GL_STATIC_DRAW);
    if (glObjectLabel) {
        GLint binding = 0;
        glGetIntegerv(kind == FarVolumeBufferKind::Vertex ? GL_ARRAY_BUFFER_BINDING
                                                          : GL_ELEMENT_ARRAY_BUFFER_BINDING,
                      &binding);
        PassGl::label_gl_object(GL_BUFFER,
                                static_cast<GLuint>(binding),
                                kind == FarVolumeBufferKind::Vertex ? "far_volume.tile.vertices"
                                                                    : "far_volume.tile.indices");
    }
}
void FarVolumeGlDriver::GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept {
    GLint64 actual = 0;
    glGetBufferParameteri64v(Target(kind), GL_BUFFER_SIZE, &actual);
    bytes = static_cast<std::int64_t>(actual);
}
void FarVolumeGlDriver::SetAttribute(FarVolumeVertexAttribute attribute,
                                     std::int32_t stride,
                                     std::size_t offset) noexcept {
    // Label only during initial layout setup, never on a draw or binding restore.
    if (attribute == FarVolumeVertexAttribute::Position && glObjectLabel) {
        GLint binding = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &binding);
        PassGl::label_gl_object(
            GL_VERTEX_ARRAY, static_cast<GLuint>(binding), "far_volume.tile.vao");
    }
    const auto location = static_cast<GLuint>(attribute);
    const auto* pointer = reinterpret_cast<const void*>(offset);
    if (attribute == FarVolumeVertexAttribute::Material)
        glVertexAttribIPointer(location, 1, GL_UNSIGNED_INT, static_cast<GLsizei>(stride), pointer);
    else if (attribute == FarVolumeVertexAttribute::Position)
        glVertexAttribPointer(
            location, 3, GL_UNSIGNED_SHORT, GL_FALSE, static_cast<GLsizei>(stride), pointer);
    else
        glVertexAttribPointer(location, 2, GL_BYTE, GL_TRUE, static_cast<GLsizei>(stride), pointer);
}
void FarVolumeGlDriver::EnableAttribute(FarVolumeVertexAttribute attribute) noexcept {
    glEnableVertexAttribArray(static_cast<GLuint>(attribute));
}
FarWorldDiagnosticDraw::FarWorldDiagnosticDraw(GBufferDiagnosticCapture* capture,
                                               const Shader* variant) noexcept
    : capture_(capture)
    , variant_(variant)
    , previous_(ActiveDiagnosticDraw()) {
    ActiveDiagnosticDraw() = this;
}

FarWorldDiagnosticDraw::~FarWorldDiagnosticDraw() {
    ActiveDiagnosticDraw() = previous_;
}

void FarWorldDiagnosticDraw::prepare(const FarWorldDrawCommand& command) noexcept {
    prepared_ = capture_ && capture_->deferred_attached();
    command_ = command;
}

bool FarWorldDiagnosticDraw::Write(std::int32_t index_count) noexcept {
    auto* capture = GBufferDiagnosticCapture::Current();
    if (!capture || !capture->deferred_attached()) {
        return true;
    }
    try {
        auto* draw = ActiveDiagnosticDraw();
        if (!draw || draw->capture_ != capture) {
            capture->unsupported("ladder_backend_identity_unavailable",
                                 0,
                                 DiagnosticOwnership::LadderFar,
                                 DiagnosticPass::GBuffer);
            return false;
        }
        const auto& command = draw->command_;
        const auto& identity = command.diagnostic_identity;
        const bool prepared = std::exchange(draw->prepared_, false);
        if (!prepared || index_count != command.index_count || index_count <= 0 ||
            identity.key.tier < 1 || identity.key.tier > World::kFarTierCount ||
            command.diagnostic_span[0] >= command.diagnostic_span[1]) {
            capture->unsupported("ladder_backend_identity_unavailable",
                                 0,
                                 DiagnosticOwnership::LadderFar,
                                 DiagnosticPass::GBuffer);
            return false;
        }
        // Fixed numeric fields keep the generated key below 512 bytes.
        const std::string mesh_key = "ladder/" + std::to_string(identity.key.tier) + "/" +
                                     std::to_string(identity.key.tx) + "/" +
                                     std::to_string(identity.key.tz) + "/epoch/" +
                                     std::to_string(identity.world_epoch) + "/content/" +
                                     std::to_string(identity.content_hash) + "/caves/" +
                                     std::to_string(identity.cave_policy) + "/bake/" +
                                     std::to_string(identity.bake_generation) + "/span/" +
                                     std::to_string(identity.span_generation) + "/" +
                                     std::to_string(command.diagnostic_span[0]) + "/" +
                                     std::to_string(command.diagnostic_span[1]);
        const DiagnosticSubmission submission{.mesh_path = {},
                                              .shader_variant = "g_buffer_ladder_far",
                                              .chunk = command.origin_chunk,
                                              .lod = identity.key.tier,
                                              .ownership = DiagnosticOwnership::LadderFar,
                                              .pass = DiagnosticPass::GBuffer,
                                              .provenance = command.diagnostic_water_indices == 0
                                                                ? DiagnosticProvenance::Sdf
                                                                : DiagnosticProvenance::Unknown,
                                              .generated_mesh = mesh_key};
        if (draw->variant_)
            capture->write(*draw->variant_, submission);
        else
            capture->write_current(submission);
        return true;
    } catch (...) {
        capture->abort();
        return false;
    }
}

bool FarVolumeGlDriver::SubmissionStateOwned() const noexcept {
    return ownership_bound_;
}

bool FarVolumeGlDriver::DrawOwnedTile(std::uint32_t vao,
                                      std::uint32_t vbo,
                                      std::uint32_t ebo,
                                      std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (!ownership_bound_ || index_count <= 0 || !vao || !vbo || !ebo || !ValidContext() ||
        !glBindVertexArray || !glBindBufferBase)
        return false;
    glBindVertexArray(vao);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, vbo);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, ebo);
    bool success = true;
    if (diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        // Per-tile-buffer draws own their buffers with zero offsets and base vertex.
        // Pooled tiles use DrawOwnedPooledTile/DrawPooledTile with an index byte
        // offset and base vertex; SSBO ranges preserve tile-local addressing.
        Luminumbra::Rendering::AttributedGl::Submit(glDrawElements,
                                                    static_cast<GLenum>(GL_TRIANGLES),
                                                    static_cast<GLsizei>(index_count),
                                                    static_cast<GLenum>(GL_UNSIGNED_INT),
                                                    nullptr);
        draw_since_error_read_ = true;
    }
    diagnostic.submitted = success;
    return diagnostic.submitted;
}

bool FarVolumeGlDriver::DrawIndexed(std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (index_count <= 0 || !ValidContext() || !glGetVertexAttribiv || !glGetIntegeri_v ||
        !glGetInteger64i_v || !glBindBufferBase || !glBindBufferRange)
        return false;
    // The fragment shader checks exact constant axes using the source triangle.
    // Alias this VAO's stores at SSBO bindings 5/6 for this draw only. Preserve
    // indexed ranges and the generic binding independently, as for ownership.
    GLint vertex_buffer = 0, index_buffer = 0;
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &vertex_buffer);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &index_buffer);
    const StandaloneTileBindings bindings;
    if (HasError() || !vertex_buffer || !index_buffer)
        return false;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, static_cast<GLuint>(vertex_buffer));
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, static_cast<GLuint>(index_buffer));
    bool success = !HasError();
    if (success && diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        // Per-tile-buffer draws own their buffers with zero offsets and base vertex.
        // Pooled tiles use DrawOwnedPooledTile/DrawPooledTile with an index byte
        // offset and base vertex; SSBO ranges preserve tile-local addressing.
        Luminumbra::Rendering::AttributedGl::Submit(glDrawElements,
                                                    static_cast<GLenum>(GL_TRIANGLES),
                                                    static_cast<GLsizei>(index_count),
                                                    static_cast<GLenum>(GL_UNSIGNED_INT),
                                                    nullptr);
        success = !HasError();
    }
    bindings.Restore();
    const bool restored = !HasError();
    diagnostic.submitted = success && restored;
    return diagnostic.submitted;
}
bool FarVolumeGlDriver::DrawOwnedPooledTile(const FarVolumePoolSlot& slot,
                                            std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (!ownership_bound_ || index_count <= 0 || !pool_ || !slot.valid() ||
        !ValidPoolSlot(slot, index_count) || !ValidContext() || !glBindVertexArray ||
        !glBindBufferRange || !glDrawElementsBaseVertex)
        return false;
    glBindVertexArray(pool_->vao);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      5,
                      pool_->vertex_buffer,
                      static_cast<GLintptr>(slot.vertex_offset),
                      static_cast<GLsizeiptr>(slot.vertex_bytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      6,
                      pool_->index_buffer,
                      static_cast<GLintptr>(slot.index_offset),
                      static_cast<GLsizeiptr>(slot.index_bytes));
    bool success = true;
    if (diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glDrawElementsBaseVertex,
            static_cast<GLenum>(GL_TRIANGLES),
            static_cast<GLsizei>(index_count),
            static_cast<GLenum>(GL_UNSIGNED_INT),
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
            static_cast<GLint>(slot.base_vertex));
        draw_since_error_read_ = true;
    }
    diagnostic.submitted = success;
    return diagnostic.submitted;
}

bool FarVolumeGlDriver::DrawPooledTile(const FarVolumePoolSlot& slot,
                                       std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (index_count <= 0 || !ValidContext() || !ValidPoolSlot(slot, index_count) ||
        !glBindVertexArray || !glBindBufferRange || !glBindBufferBase || !glBindBuffer ||
        !glDrawElementsBaseVertex || !glGetIntegerv || !glGetIntegeri_v || !glGetInteger64i_v)
        return false;
    if (HasError())
        return false;
    GLint saved_vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
    const StandaloneTileBindings bindings;
    if (HasError())
        return false;
    glBindVertexArray(pool_->vao);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      5,
                      pool_->vertex_buffer,
                      static_cast<GLintptr>(slot.vertex_offset),
                      static_cast<GLsizeiptr>(slot.vertex_bytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      6,
                      pool_->index_buffer,
                      static_cast<GLintptr>(slot.index_offset),
                      static_cast<GLsizeiptr>(slot.index_bytes));
    bool success = !HasError();
    if (success && diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glDrawElementsBaseVertex,
            static_cast<GLenum>(GL_TRIANGLES),
            static_cast<GLsizei>(index_count),
            static_cast<GLenum>(GL_UNSIGNED_INT),
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
            static_cast<GLint>(slot.base_vertex));
        success = !HasError();
    }
    bindings.Restore();
    glBindVertexArray(static_cast<GLuint>(saved_vao));
    const bool restored = !HasError();
    diagnostic.submitted = success && restored;
    return diagnostic.submitted;
}
} // namespace Luminumbra::Rendering
