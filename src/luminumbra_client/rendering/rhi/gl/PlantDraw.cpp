#include "../PlantDraw.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "../PassResources.h"
#include "Compute.h"
#include "FrameBuffers.h"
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
// Every Vulkan device lets a shader read this much of a buffer.
constexpr GLint64 vulkan_block_limit = 1 << 27;

struct Store {
    StorageBuffer buffer;
    std::size_t capacity = 0;

    bool upload(std::span<const std::byte> bytes,
                const char* label,
                BufferUsage usage = BufferUsage::Storage) {
        if (bytes.size() <= capacity)
            return buffer.update(0, bytes.size(), bytes.data());
        if (!buffer.allocate(bytes.size(), label, usage, bytes.data()))
            return false;
        capacity = bytes.size();
        return true;
    }

    GLuint name() const {
        return Gl::buffer_name(buffer.handle());
    }
};

} // namespace

struct PlantDraw::Storage {
    GLuint vao = 0;
    Store vertices, indices, offsets;
    StorageBuffer changes;
    // Streams only for the plants that change stage. Empty at rest.
    Store orders, starts;
    StorageBuffer grows;
    u32 order_count = 0, start_count = 0;
    u32 live_base = 0, live_count = 0;
    GLint64 block_limit = 0;
    SceneGeometry geometry;
    RenderResourceRegistry external;

    ~Storage() {
        geometry = {};
        if (vao)
            glDeleteVertexArrays(1, &vao);
    }
};

PlantDraw::PlantDraw() = default;
PlantDraw::~PlantDraw() = default;

void PlantDraw::init_buffers() {
    auto next = std::make_unique<Storage>();
    if (without_opengl()) {
        next->block_limit = vulkan_block_limit;
        destroy_buffers();
        storage_ = std::move(next);
        return;
    }
    glCreateVertexArrays(1, &next->vao);
    if (!next->vao)
        return;
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &next->block_limit);
    Gl::label_gl_object(GL_VERTEX_ARRAY, next->vao, "plant_procgen.vao");
    const auto attribute = [&](GLuint location, GLint lanes, GLuint offset) {
        glEnableVertexArrayAttrib(next->vao, location);
        glVertexArrayAttribFormat(next->vao, location, lanes, GL_FLOAT, GL_FALSE, offset);
        glVertexArrayAttribBinding(next->vao, location, 0);
    };
    attribute(0, 3, offsetof(PlantVertex, pos));
    attribute(1, 3, offsetof(PlantVertex, normal));
    attribute(2, 2, offsetof(PlantVertex, uv));
    attribute(3, 3, offsetof(PlantVertex, color));
    destroy_buffers();
    storage_ = std::move(next);
}

void PlantDraw::destroy_buffers() {
    storage_.reset();
    signature_ = 0;
    count_ = 0;
}

std::vector<PlantVertex> PlantDraw::read_vertex_store() const {
    if (!storage_ || !storage_->vertices.capacity)
        return {};
    std::vector<PlantVertex> mesh(storage_->vertices.capacity / sizeof(PlantVertex));
    const auto handle = storage_->vertices.buffer.handle();
    if (auto* device = PassResources::owner(handle)) {
        if (!device->read(handle, std::as_writable_bytes(std::span(mesh))))
            mesh.clear();
        return mesh;
    }
    glGetNamedBufferSubData(storage_->vertices.name(),
                            0,
                            static_cast<GLsizeiptr>(mesh.size() * sizeof(PlantVertex)),
                            mesh.data());
    return mesh;
}

void PlantDraw::set_plants(std::span<const PlantVertex> vertices,
                           std::span<const u32> indices,
                           u64 signature,
                           std::span<const Vec3> live_offsets) {
    if (count_ && signature_ == signature)
        return;
    signature_ = signature;
    count_ = 0;
    if (!storage_)
        return;
    // Retire the previous range even on clear or refusal. Keep both stores.
    storage_->geometry = {};
    storage_->live_count = 0;
    if (vertices.empty() || indices.empty() || vertices.size() > max_count / sizeof(PlantVertex) ||
        indices.size() > max_count / sizeof(u32) ||
        std::ranges::any_of(indices, [&](u32 index) { return index >= vertices.size(); }))
        return;
    const bool placed = storage_->vertices.upload(
        std::as_bytes(vertices), "plant_procgen.vbo", BufferUsage::Vertex);
    const auto count = static_cast<u32>(indices.size());
    if (auto* device = PassResources::current()) {
        if (placed)
            storage_->geometry = Gl::Resources::adopt(
                device->create_plants(storage_->vertices.buffer.handle(),
                                      static_cast<std::uint32_t>(vertices.size()),
                                      indices));
    } else {
        const bool complete =
            placed && storage_->indices.upload(std::as_bytes(indices), "plant_procgen.ebo");
        // Preserve the pass's existing exit binding without editing the caller's VAO.
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        if (!complete)
            return;
        glVertexArrayVertexBuffer(
            storage_->vao, 0, storage_->vertices.name(), 0, sizeof(PlantVertex));
        glVertexArrayElementBuffer(storage_->vao, storage_->indices.name());
        storage_->geometry =
            Gl::Resources::borrow_indexed(storage_->vao, static_cast<u32>(vertices.size()), count);
    }
    if (!storage_->geometry.handle())
        return;
    count_ = count;

    // The full upload is drawable even if the optional compute stores cannot
    // be allocated. In that case the next edit uses CPU composition again.
    if (live_offsets.empty() || live_offsets.size() > vertices.size() ||
        storage_->vertices.capacity > static_cast<std::size_t>(storage_->block_limit) ||
        !storage_->offsets.upload(std::as_bytes(live_offsets), "plant_procgen.offsets"))
        return;
    if (!storage_->changes.handle() &&
        !storage_->changes.allocate(kMaxChanges * sizeof(PlantScale), "plant_procgen.changes"))
        return;
    storage_->live_base = static_cast<u32>(vertices.size() - live_offsets.size());
    storage_->live_count = static_cast<u32>(live_offsets.size());
}

bool PlantDraw::scale_plants(ProgramHandle program,
                             std::span<const PlantScale> changes,
                             u64 signature) {
    static_assert(sizeof(PlantVertex) == 11 * sizeof(float));
    static_assert(sizeof(PlantScale) == 6 * sizeof(float));
    static_assert(sizeof(Vec3) == 3 * sizeof(float));
    if (!program || !count_ || !storage_ || changes.empty() || changes.size() > kMaxChanges)
        return false;
    u32 end = 0;
    for (const auto& change : changes) {
        if (!change.count || change.first < end || change.first >= storage_->live_count ||
            change.count > storage_->live_count - change.first)
            return false;
        end = change.first + change.count;
    }
    if (!storage_->changes.update(0, changes.size_bytes(), changes.data()))
        return false;
    const BufferView buffers[]{{storage_->offsets.buffer.handle()},
                               {storage_->changes.handle()},
                               {storage_->vertices.buffer.handle(),
                                NextUse::Vertex | NextUse::Storage | NextUse::CopySource}};
    const ComputeValue constants[]{storage_->live_base};
    if (!current_device().graphics().dispatch({.program = program,
                                               .x = static_cast<u32>(changes.size()),
                                               .buffers = buffers,
                                               .constants = constants,
                                               .exit = ComputeExit::UnbindBuffers}))
        return false;
    signature_ = signature;
    return true;
}

bool PlantDraw::set_growth_streams(std::span<const float> order, std::span<const u32> start_words) {
    static_assert(sizeof(PlantGrow) == 9 * sizeof(float));
    if (!storage_ || order.empty() || start_words.size() % 2 != 0 ||
        order.size() > storage_->live_count ||
        order.size() * sizeof(float) > static_cast<std::size_t>(storage_->block_limit))
        return false;
    if (start_words.size_bytes() > static_cast<std::size_t>(storage_->block_limit))
        return false;
    // The kernel binds both streams, so an absent start stream is one unread place.
    constexpr std::array<u32, 2> unread{};
    const auto words = start_words.empty() ? std::span<const u32>(unread) : start_words;
    if (!storage_->orders.upload(std::as_bytes(order), "plant_procgen.growth_order") ||
        !storage_->starts.upload(std::as_bytes(words), "plant_procgen.growth_start"))
        return false;
    storage_->order_count = static_cast<u32>(order.size());
    storage_->start_count = static_cast<u32>(start_words.size() / 2);
    return true;
}

std::size_t PlantDraw::growth_stream_bytes() const {
    if (!storage_ || !storage_->order_count)
        return 0;
    return storage_->order_count * sizeof(float) + storage_->start_count * 2 * sizeof(u32);
}

void PlantDraw::release_growth_streams() {
    if (!storage_)
        return;
    for (auto* store : {&storage_->orders, &storage_->starts}) {
        store->buffer.reset();
        store->capacity = 0;
    }
    storage_->order_count = storage_->start_count = 0;
}

bool PlantDraw::grow_plants(ProgramHandle program, std::span<const PlantGrow> plants) {
    if (!program || !count_ || !storage_ || plants.empty() || plants.size() > kMaxChanges ||
        !storage_->order_count)
        return false;
    u32 end = 0;
    for (const auto& plant : plants) {
        if (!plant.count || plant.first < end || plant.first >= storage_->live_count ||
            plant.count > storage_->live_count - plant.first ||
            plant.order_first > storage_->order_count ||
            plant.count > storage_->order_count - plant.order_first ||
            (plant.start_first != PlantGrow::kNoStart &&
             (plant.start_first > storage_->start_count ||
              plant.count > storage_->start_count - plant.start_first)) ||
            !(plant.progress >= 0.f && plant.progress <= 1.f) || !(plant.scale > 0.f))
            return false;
        end = plant.first + plant.count;
    }
    if (!storage_->grows.handle() &&
        !storage_->grows.allocate(kMaxChanges * sizeof(PlantGrow), "plant_procgen.grows"))
        return false;
    if (!storage_->grows.update(0, plants.size_bytes(), plants.data()))
        return false;
    const BufferView buffers[]{{storage_->offsets.buffer.handle()},
                               {storage_->grows.handle()},
                               {storage_->vertices.buffer.handle(),
                                NextUse::Vertex | NextUse::Storage | NextUse::CopySource},
                               {storage_->orders.buffer.handle()},
                               {storage_->starts.buffer.handle()}};
    const ComputeValue constants[]{storage_->live_base};
    return current_device().graphics().dispatch({.program = program,
                                                 .x = static_cast<u32>(plants.size()),
                                                 .buffers = buffers,
                                                 .constants = constants,
                                                 .exit = ComputeExit::UnbindBuffers});
}

std::optional<SceneDraw>
PlantDraw::prepare(const RenderContext& ctx,
                   ProgramHandle program,
                   std::optional<GBufferDiagnosticAttachment>& diagnostic_attachment) {
    // Only OpenGL has a current target to draw into. Elsewhere the caller names it.
    const bool vulkan = without_opengl();
    if (!count_ || !storage_ || (vulkan ? !program || !ctx.registry : !Gl::program_name(program)))
        return {};
    auto& registry = ctx.registry ? *ctx.registry : storage_->external;
    const auto target =
        vulkan ? ctx.gbuffer_fbo : Gl::Resources::inherited_target(registry, ctx.registry);
    if (!target || (ctx.gbuffer_fbo && ctx.gbuffer_fbo != target))
        return {};
    const Extent extent{ctx.internal_w(), ctx.internal_h()};
    SceneDraw draw{history_class,
                   registry,
                   program,
                   storage_->geometry.handle(),
                   {target, extent, SceneDestination::InheritedStage, outputs},
                   IndexedRange{count_}};
    draw.raster.cull = Cull::None;
    if (!ctx.registry && !glIsEnabled(GL_DEPTH_TEST))
        draw.raster.depth = DepthTest::Disabled;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        if (!vulkan && !Gl::validate_stage(draw)) {
            capture->abort();
            return {};
        }
        GBuffer buffer{};
        buffer.owner = &registry;
        buffer.target = target;
        if (vulkan) {
            buffer.images[0] = ctx.gbuffer_position;
        } else {
            GLint position = 0;
            glGetNamedFramebufferAttachmentParameteriv(Gl::Resources::name(registry, target),
                                                       GL_COLOR_ATTACHMENT0,
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                       &position);
            buffer.images[0] = Gl::Resources::import_texture(
                registry, "plant.position", static_cast<GLuint>(position));
        }
        diagnostic_attachment.emplace(buffer, DiagnosticExtent{extent.width, extent.height});
        draw.target.diagnostic_ids = capture->deferred_attached();
    }
    return draw;
}

} // namespace Luminumbra::Rendering::Rhi
