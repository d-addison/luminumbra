#include "../SceneStorage.h"
#include "../../FarVolumeGpuBackend.h"
#include "../../RenderContext.h"
#include "../PassResources.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <array>
#include <glad/glad.h>
#include <limits>
#include <string>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
using Gl::Resources;
constexpr std::size_t kMaxFreeChunkRenderSlots = 2048;
constexpr std::size_t kMaxFreeWaterRenderSlots = 1024;

void delete_geometry(RenderResourceRegistry& registry, GeometryHandle geometry) {
    const auto vao = Resources::name(registry, geometry);
    if (registry.release(geometry) && vao)
        glDeleteVertexArrays(1, &vao);
}

bool upload(GLenum target, std::size_t bytes, const void* source, bool grow) {
    const auto size = static_cast<GLsizeiptr>(bytes);
    if (grow)
        glBufferData(target, size, source, GL_STATIC_DRAW);
    else
        glBufferSubData(target, 0, size, source);
    if (glGetError() != GL_NO_ERROR)
        return false;
    GLint64 actual = 0;
    glGetBufferParameteri64v(target, GL_BUFFER_SIZE, &actual);
    return glGetError() == GL_NO_ERROR && (grow ? actual == size : actual >= size);
}

PositionMesh create_quad(RenderResourceRegistry& registry,
                         std::span<const float> data,
                         const std::string& label,
                         bool textured) {
    if (auto* other = PassResources::current())
        return {registry.create_mesh(
                    *other, textured ? MeshShape::TexturedStrip : MeshShape::Triangles, data),
                {}};
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    if (glGetError() == GL_NO_ERROR && vao && vbo) {
        glBindVertexArray(vao);
        Gl::label_gl_object(GL_VERTEX_ARRAY, vao, label + ".vao");
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        Gl::label_gl_object(GL_BUFFER, vbo, label + ".vbo");
        const bool uploaded = upload(GL_ARRAY_BUFFER, data.size_bytes(), data.data(), true);
        const auto stride = static_cast<GLsizei>((textured ? 5u : 3u) * sizeof(float));
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, nullptr);
        if (textured) {
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(
                1, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(3 * sizeof(float)));
        }
        glBindVertexArray(0);
        if (glGetError() == GL_NO_ERROR && uploaded)
            return {Resources::import_geometry(registry, label, vao),
                    Gl::frame_buffers().insert_buffer(vbo, data.size_bytes())};
    }
    glDeleteVertexArrays(1, &vao);
    glDeleteBuffers(1, &vbo);
    return {};
}

void destroy_quad(RenderResourceRegistry& registry, PositionMesh& mesh) {
    if (!mesh.geometry)
        return;
    delete_geometry(registry, mesh.geometry);
    Gl::release_buffer(mesh.vertices);
    mesh = {};
}
} // namespace

SceneStorage::~SceneStorage() {
    destroy();
}

bool SceneStorage::init_screen_quad() {
    if (screen())
        return true;
    constexpr auto strip =
        std::to_array<float>({-1, 1, 0, 0, 1, -1, -1, 0, 0, 0, 1, 1, 0, 1, 1, 1, -1, 0, 1, 0});
    // A bottom-anchored XY unit square for both tint and accumulation.
    constexpr auto pane = std::to_array<float>(
        {-0.5f, 0, 0, 0.5f, 0, 0, 0.5f, 1, 0, -0.5f, 0, 0, 0.5f, 1, 0, -0.5f, 1, 0});
    screen_ = create_quad(registry_, strip, "screen_quad", true);
    if (!screen())
        return false;
    glass_ = create_quad(registry_, pane, "glass_quad", false);
    if (!glass()) {
        destroy_quad(registry_, screen_);
        return false;
    }
    if (!screen_.vertices)
        return true; // The ledger counts OpenGL buffers.
    registry_.track_buffer_allocation("screen_quad", screen_.vertices, sizeof(strip));
    registry_.track_buffer_allocation("glass_quad", glass_.vertices, sizeof(pane));
    return true;
}

FullscreenInputs SceneStorage::fullscreen() const {
    return {registry_.lit_scene(), registry_.texture("gbuffer_depth"), screen()};
}

void SceneStorage::populate_fullscreen(RenderContext& ctx) const {
    ctx.registry = &registry_;
    ctx.fullscreen = fullscreen();
}

void SceneStorage::delete_water_slot(WaterRenderData& data) {
    delete_geometry(registry_, data.geometry);
    for (const auto buffer : {data.vertices, data.indices}) {
        if (!buffer)
            continue; // Another device keeps both inside the geometry.
        registry_.forget_buffer_allocation(Gl::buffer_name(buffer));
        Gl::release_buffer(buffer);
    }
    data = {};
}

void SceneStorage::recycle_water(WaterRenderData data) {
    if (!data.vertices || free_water_.size() >= kMaxFreeWaterRenderSlots) {
        delete_water_slot(data);
        return;
    }
    // Invalidate captured draws immediately, even while retaining the native
    // allocation for a later upload of the same size and chunk ID.
    Resources::renew_geometry(registry_, data.geometry);
    data.mesh_version = data.element_count = data.frames_since_inactive = 0;
    data.ladder_upload_version.reset();
    data.water_surface_cells.clear();
    data.water_mesh_summary.reset();
    free_water_.push_back(std::move(data));
}

void SceneStorage::upload_water_mesh(ChunkID id,
                                     IVec3 coords,
                                     const ChunkMeshPayload& payload,
                                     bool ladder,
                                     bool audit,
                                     SlotStats stats) {
    if (!payload.has_mesh())
        return;

    auto* const device = PassResources::current();
    FarVolumeGpuSizes checked_sizes;
    if (payload.vertices.size() > std::numeric_limits<u32>::max() ||
        payload.indices.size() > std::numeric_limits<u32>::max() ||
        !CheckFarVolumeGpuSizes(
            payload.vertices.size(), payload.indices.size(), checked_sizes, sizeof(VoxelVertex)) ||
        (!device && glGetError() != GL_NO_ERROR)) {
        ++stats.failures;
        return;
    }
    std::vector<std::int32_t> water_surface_cells;
    if (ladder && !BuildFarWorldWaterSurfaceCells(
                      payload.vertices, payload.indices, coords.y, water_surface_cells)) {
        ++stats.failures;
        return;
    }
    std::optional<WaterMeshSummary> summary;
    if (audit) {
        const glm::vec3 origin =
            glm::vec3(coords) * glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        summary = SummarizeWaterMesh(payload.vertices, payload.indices, origin);
    }

    // Stage separately. A failed write must leave both the old bytes and
    // their presentation certificate intact for the next draw.
    const auto vertex_count = static_cast<u32>(payload.vertices.size());
    const auto index_count = static_cast<u32>(payload.indices.size());
    const std::string label = "water.chunk." + std::to_string(id);
    WaterRenderData data;
    const auto publish = [&] {
        data.ladder_upload_version =
            ladder ? std::optional<u32>(payload.mesh_version) : std::nullopt;
        data.water_surface_cells = std::move(water_surface_cells);
        data.water_mesh_summary = std::move(summary);
        data.element_count = index_count;
        data.mesh_version = payload.mesh_version;
        auto [it, inserted] = water.try_emplace(id, std::move(data));
        ++water_revision_;
        if (!inserted) {
            auto previous = std::move(it->second);
            it->second = std::move(data);
            recycle_water(std::move(previous));
        }
    };
    if (device) {
        data.geometry = registry_.create_ground(*device, vertex_count, index_count);
        if (!data.geometry ||
            !device->write(data.geometry, 0, payload.vertices, 0, payload.indices)) {
            delete_water_slot(data);
            ++stats.failures;
            return;
        }
        data.vertex_capacity = vertex_count;
        data.index_capacity = index_count;
        publish();
        ++stats.created;
        return;
    }
    const bool created = free_water_.empty();
    if (created) {
        GLuint vao = 0, vbo = 0, ebo = 0;
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &ebo);
        data.geometry = Resources::track<ResourceKind::Geometry>(registry_, vao);
        data.vertices = Gl::frame_buffers().insert_buffer(vbo, checked_sizes.vertex_bytes);
        data.indices = Gl::frame_buffers().insert_buffer(ebo, checked_sizes.index_bytes);
    } else {
        data = std::move(free_water_.back());
        free_water_.pop_back();
    }
    const auto vao = Resources::name(registry_, data.geometry);
    const auto vbo = Gl::buffer_name(data.vertices);
    const auto ebo = Gl::buffer_name(data.indices);
    if (glGetError() != GL_NO_ERROR || !vao || !vbo || !ebo) {
        delete_water_slot(data);
        ++stats.failures;
        return;
    }
    const bool grow = data.vertex_capacity < vertex_count || data.index_capacity < index_count;
    glBindVertexArray(vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, vao, label + ".vao");
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    Gl::label_gl_object(GL_BUFFER, vbo, label + ".vbo");
    const bool vertex_uploaded =
        upload(GL_ARRAY_BUFFER, checked_sizes.vertex_bytes, payload.vertices.data(), grow);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    Gl::label_gl_object(GL_BUFFER, ebo, label + ".ebo");
    const bool index_uploaded =
        upload(GL_ELEMENT_ARRAY_BUFFER, checked_sizes.index_bytes, payload.indices.data(), grow);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          sizeof(VoxelVertex),
                          reinterpret_cast<const void*>(offsetof(VoxelVertex, position)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          sizeof(VoxelVertex),
                          reinterpret_cast<const void*>(offsetof(VoxelVertex, normal)));
    glBindVertexArray(0);
    const bool attributes_valid = glGetError() == GL_NO_ERROR;
    if (!vertex_uploaded || !index_uploaded || !attributes_valid) {
        delete_water_slot(data);
        ++stats.failures;
        return;
    }
    if (grow) {
        if (!created) {
            auto& buffers = Gl::frame_buffers();
            buffers.retire(data.vertices);
            buffers.retire(data.indices);
            data.vertices = buffers.insert_buffer(vbo, checked_sizes.vertex_bytes);
            data.indices = buffers.insert_buffer(ebo, checked_sizes.index_bytes);
        }
        registry_.record_buffer_allocation(vbo, checked_sizes.vertex_bytes);
        registry_.record_buffer_allocation(ebo, checked_sizes.index_bytes);
        data.vertex_capacity = vertex_count;
        data.index_capacity = index_count;
    }
    publish();
    if (created)
        ++stats.created;
    else if (grow)
        ++stats.grown;
    else
        ++stats.reused;
}

bool SceneStorage::upload_chunk_mesh(ChunkID id, const ChunkMeshPayload& payload, SlotStats stats) {
    if (!payload.has_mesh())
        return false;
    if (payload.vertices.size() > std::numeric_limits<u32>::max() ||
        payload.indices.size() > std::numeric_limits<u32>::max()) {
        ++stats.failures;
        return false;
    }
    auto [it, inserted] = chunks.try_emplace(id);
    ChunkRenderData& render_data = it->second;
    const bool recycled = inserted && !free_chunks_.empty();
    if (recycled) {
        render_data = std::move(free_chunks_.back());
        free_chunks_.pop_back();
    } else if (inserted) {
        ++stats.created;
    }

    const auto vertex_count = static_cast<u32>(payload.vertices.size());
    const auto index_count = static_cast<u32>(payload.indices.size());
    const bool resident = render_data.pool_handle != ChunkRenderData::kInvalidPoolHandle;
    const auto label = std::to_string(id);
    const u32 new_handle = pool.update(render_data.pool_handle,
                                       payload.vertices.data(),
                                       vertex_count,
                                       payload.indices.data(),
                                       index_count,
                                       label.c_str());
    if (new_handle == ChunkRenderData::kInvalidPoolHandle) {
        ++stats.failures;
        return false;
    }
    const auto& alloc = pool.allocation(new_handle);
    if (resident && (alloc.vertex_slot > render_data.vertex_capacity ||
                     alloc.index_slot > render_data.index_capacity))
        ++stats.grown;
    else if (resident || recycled)
        ++stats.reused;

    render_data.pool_handle = new_handle;
    render_data.vertex_capacity = alloc.vertex_slot;
    render_data.index_capacity = alloc.index_slot;
    render_data.element_count = index_count;
    render_data.mesh_version = payload.mesh_version;
    render_data.refinement = payload.refinement;
    render_data.diagnostic_lod = payload.diagnostic_lod;
    render_data.frames_since_inactive = 0;
    return true;
}

void SceneStorage::unload_water(ChunkID id) {
    auto it = water.find(id);
    if (it != water.end()) {
        recycle_water(std::move(it->second));
        water.erase(it);
        ++water_revision_;
    }
}

bool SceneStorage::unload_chunk(ChunkID id) {
    auto it = chunks.find(id);
    if (it == chunks.end())
        return false;
    auto& data = it->second;
    const bool resident = data.pool_handle != ChunkRenderData::kInvalidPoolHandle;
    if (resident)
        pool.free(data.pool_handle);
    // A terrain slot is only a CPU record. Never recycle a live allocation.
    if (free_chunks_.size() < kMaxFreeChunkRenderSlots) {
        data = {};
        free_chunks_.push_back(std::move(data));
    }
    chunks.erase(it);
    return resident;
}

void SceneStorage::clear_records() {
    ++water_revision_;
    chunks.clear();
    free_chunks_.clear();
    for (auto& [id, data] : water) {
        (void)id;
        delete_water_slot(data);
    }
    water.clear();
    for (auto& data : free_water_)
        delete_water_slot(data);
    free_water_.clear();
}

void SceneStorage::clear() {
    clear_records();
    pool.clear();
}

void SceneStorage::destroy() {
    clear_records();
    if (!pool.empty())
        pool.destroy();
    destroy_quad(registry_, screen_);
    destroy_quad(registry_, glass_);
}

} // namespace Luminumbra::Rendering::Rhi
