#include "../PlantDraw.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering::Rhi {
namespace {

constexpr auto max_count = std::numeric_limits<GLsizei>::max();
constexpr std::array<SceneColor, 4> outputs{};

struct Store {
    GLuint name = 0;
    GLsizeiptr capacity = 0;

    bool upload(std::span<const std::byte> bytes) {
        // Use the array target even for indices so no caller VAO is edited.
        const auto size = static_cast<GLsizeiptr>(bytes.size());
        glBindBuffer(GL_ARRAY_BUFFER, name);
        if (size > capacity) {
            glBufferData(GL_ARRAY_BUFFER, size, bytes.data(), GL_STATIC_DRAW);
            GLint64 allocated = 0;
            glGetBufferParameteri64v(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &allocated);
            if (allocated != size)
                return false;
            capacity = size;
        } else {
            glBufferSubData(GL_ARRAY_BUFFER, 0, size, bytes.data());
        }
        return true;
    }
};

} // namespace

struct PlantDraw::Storage {
    GLuint vao = 0;
    Store vertices, indices;
    SceneGeometry geometry;
    RenderResourceRegistry external;

    ~Storage() {
        geometry = {};
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (indices.name)
            glDeleteBuffers(1, &indices.name);
        if (vertices.name)
            glDeleteBuffers(1, &vertices.name);
    }
};

PlantDraw::PlantDraw() = default;
PlantDraw::~PlantDraw() = default;

void PlantDraw::init_buffers() {
    auto next = std::make_unique<Storage>();
    glGenVertexArrays(1, &next->vao);
    glGenBuffers(1, &next->vertices.name);
    glGenBuffers(1, &next->indices.name);
    if (!next->vao || !next->vertices.name || !next->indices.name)
        return;
    glBindVertexArray(next->vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, next->vao, "plant_procgen.vao");
    glBindBuffer(GL_ARRAY_BUFFER, next->vertices.name);
    Gl::label_gl_object(GL_BUFFER, next->vertices.name, "plant_procgen.vbo");
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, next->indices.name);
    Gl::label_gl_object(GL_BUFFER, next->indices.name, "plant_procgen.ebo");
    const auto attribute = [](GLuint location, GLint lanes, std::size_t offset) {
        glEnableVertexAttribArray(location);
        glVertexAttribPointer(location,
                              lanes,
                              GL_FLOAT,
                              GL_FALSE,
                              sizeof(PlantVertex),
                              reinterpret_cast<const void*>(offset));
    };
    attribute(0, 3, offsetof(PlantVertex, pos));
    attribute(1, 3, offsetof(PlantVertex, normal));
    attribute(2, 2, offsetof(PlantVertex, uv));
    attribute(3, 3, offsetof(PlantVertex, color));
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    destroy_buffers();
    storage_ = std::move(next);
}

void PlantDraw::destroy_buffers() {
    storage_.reset();
    signature_ = 0;
    count_ = 0;
}

std::vector<PlantVertex> PlantDraw::read_vertex_store() const {
    if (!storage_ || !storage_->vertices.name)
        return {};
    std::vector<PlantVertex> mesh(static_cast<std::size_t>(storage_->vertices.capacity) /
                                  sizeof(PlantVertex));
    glGetNamedBufferSubData(storage_->vertices.name,
                            0,
                            static_cast<GLsizeiptr>(mesh.size() * sizeof(PlantVertex)),
                            mesh.data());
    return mesh;
}

void PlantDraw::set_plants(std::span<const PlantVertex> vertices,
                           std::span<const u32> indices,
                           u64 signature) {
    if (count_ && signature_ == signature)
        return;
    signature_ = signature;
    count_ = 0;
    if (!storage_)
        return;
    // Retire the previous range even on clear or refusal. Keep both stores.
    storage_->geometry = {};
    if (vertices.empty() || indices.empty() || vertices.size() > max_count / sizeof(PlantVertex) ||
        indices.size() > max_count / sizeof(u32) ||
        std::ranges::any_of(indices, [&](u32 index) { return index >= vertices.size(); }))
        return;
    const bool complete = storage_->vertices.upload(std::as_bytes(vertices)) &&
                          storage_->indices.upload(std::as_bytes(indices));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (!complete)
        return;
    const auto count = static_cast<u32>(indices.size());
    storage_->geometry =
        Gl::Resources::borrow_indexed(storage_->vao, static_cast<u32>(vertices.size()), count);
    if (storage_->geometry.handle())
        count_ = count;
}

std::optional<SceneDraw>
PlantDraw::prepare(const RenderContext& ctx,
                   ProgramHandle program,
                   std::optional<GBufferDiagnosticAttachment>& diagnostic_attachment) {
    if (!count_ || !storage_ || !Gl::program_name(program))
        return {};
    auto& registry = ctx.registry ? *ctx.registry : storage_->external;
    const auto target = Gl::Resources::inherited_target(registry, ctx.registry);
    if (!target)
        return {};
    const Extent extent{ctx.internal_w(), ctx.internal_h()};
    SceneDraw draw{registry,
                   program,
                   storage_->geometry.handle(),
                   {target, extent, SceneDestination::InheritedStage, outputs},
                   IndexedRange{count_}};
    draw.raster.cull = Cull::None;
    if (!ctx.registry && !glIsEnabled(GL_DEPTH_TEST))
        draw.raster.depth = DepthTest::Disabled;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        if (!Gl::validate_stage(draw)) {
            capture->abort();
            return {};
        }
        GBuffer buffer{};
        buffer.fbo_id = Gl::Resources::name(registry, target);
        GLint position = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            buffer.fbo_id, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &position);
        buffer.position_texture = static_cast<GLuint>(position);
        diagnostic_attachment.emplace(buffer, DiagnosticExtent{extent.width, extent.height});
        draw.target.diagnostic_ids = capture->deferred_attached();
    }
    return draw;
}

} // namespace Luminumbra::Rendering::Rhi
