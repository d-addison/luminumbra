#include "rendering/rhi/FarUpload.h"
#include "../GraphicsDevice.h"
#include "FarTilePool.h"
#include "luminumbra_common/world/Chunk.h"
#include "rendering/passes/PassGlHelpers.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <limits>

namespace Luminumbra::Rendering {
namespace {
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

} // namespace

FarVolumeGlDriver::FarVolumeGlDriver(const FarVolumeGlPoolConfig& config) noexcept
    : pool_config_(SelectPool(config))
    , context_(glfwGetCurrentContext())
    , owner_(std::this_thread::get_id()) {}

FarVolumeGlDriver::~FarVolumeGlDriver() noexcept {
    if (pool_) {
        if (pool_->geometry.vertices().live_count() || pool_->geometry.indices().live_count())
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
    const auto vertex_capacity = created->geometry.vertices().capacity_bytes();
    const auto index_capacity = created->geometry.indices().capacity_bytes();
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
    // D3D12 has no three-component 16-bit format, so layered drivers would convert the
    // whole pool for each draw. The shader ignores w, which overlaps the normal.
    glVertexArrayAttribFormat(created->vao,
                              0,
                              4,
                              GL_UNSIGNED_SHORT,
                              GL_FALSE,
                              static_cast<GLuint>(offsetof(FarTileVertex, position)));
    glVertexArrayAttribFormat(
        created->vao, 1, 4, GL_BYTE, GL_TRUE, static_cast<GLuint>(kFarTileNormalAttributeOffset));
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
    FarVolumePoolSlot acquired;
    if (!pool_->geometry.Allocate(vertex_bytes, index_bytes, acquired))
        return false;
    pool_->vertex_store.Upload(
        pool_->vertex_buffer, {.offset = acquired.vertex_offset, .bytes = vertex_bytes}, vertices);
    pool_->index_store.Upload(
        pool_->index_buffer, {.offset = acquired.index_offset, .bytes = index_bytes}, indices);
    if (HasError()) {
        pool_->geometry.Release(acquired);
        for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {}
        return false;
    }
    slot = acquired;
    return true;
}

void FarVolumeGlDriver::ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept {
    // Rollback can run after loss of the current context, but only on its owner.
    if (std::this_thread::get_id() == owner_ && pool_)
        pool_->geometry.Release(slot);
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
            location, 4, GL_UNSIGNED_SHORT, GL_FALSE, static_cast<GLsizei>(stride), pointer);
    else
        glVertexAttribPointer(location, 4, GL_BYTE, GL_TRUE, static_cast<GLsizei>(stride), pointer);
}
void FarVolumeGlDriver::EnableAttribute(FarVolumeVertexAttribute attribute) noexcept {
    glEnableVertexAttribArray(static_cast<GLuint>(attribute));
}

namespace Rhi {
struct FarRegionStorage {
    GLuint vao = 0, vbo = 0, ebo = 0;
    std::unique_ptr<RegionMesh> other; // On a device other than OpenGL, instead of the names.
};

void ReleaseFarRegion::operator()(FarRegionStorage* storage) const noexcept {
    auto& region = *storage;
    if (region.vao) {
        glDeleteVertexArrays(1, &region.vao);
    }
    if (region.vbo) {
        glDeleteBuffers(1, &region.vbo);
    }
    if (region.ebo) {
        glDeleteBuffers(1, &region.ebo);
    }
    delete storage;
}

const RegionMesh* region_mesh(const FarRegionMesh& mesh) {
    return mesh ? mesh->other.get() : nullptr;
}

void bind_far_region(const FarRegionMesh& mesh) {
    glBindVertexArray(mesh->vao);
}

FarRegionMesh upload_far_region(std::span<const VoxelVertex> vertices,
                                std::span<const std::uint32_t> indices,
                                const std::string& label) {
    FarRegionMesh storage(new FarRegionStorage);
    auto& region = *storage;
    if (current_device().capabilities().backend != Backend::Gl) {
        if (!indices.empty())
            region.other = current_device().create_region(vertices, indices);
        return storage;
    }
    glGenVertexArrays(1, &region.vao);
    glGenBuffers(1, &region.vbo);
    glGenBuffers(1, &region.ebo);
    glBindVertexArray(region.vao);
    PassGl::label_gl_object(GL_VERTEX_ARRAY, region.vao, label + ".vao");
    glBindBuffer(GL_ARRAY_BUFFER, region.vbo);
    PassGl::label_gl_object(GL_BUFFER, region.vbo, label + ".vbo");
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(vertices.size_bytes()),
                 vertices.data(),
                 GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, region.ebo);
    PassGl::label_gl_object(GL_BUFFER, region.ebo, label + ".ebo");
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(indices.size_bytes()),
                 indices.data(),
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(
        0, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void*)offsetof(VoxelVertex, position));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void*)offsetof(VoxelVertex, normal));
    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(
        2, 1, GL_UNSIGNED_INT, sizeof(VoxelVertex), (void*)offsetof(VoxelVertex, material_id));
    glBindVertexArray(0);
    return storage;
}
} // namespace Rhi
} // namespace Luminumbra::Rendering
