#include "../ParticleDraw.h"
#include "../../DiagnosticDrawTable.h"
#include "../../FarWorldReplay.h"
#include "../../GBufferTargets.h"
#include "../../Shader.h"
#include "../PassResources.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "rendering/AttributedGl.h"

#include <glad/glad.h>
#include <optional>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {

using InstanceRecord = ParticleInstance;
using HistoryRecord = ParticleMotionHistory;
constexpr auto kMaxInstances = ParticleBuffers::kMaxInstances;
constexpr auto kRingFrames = ParticleBuffers::kRingFrames;

struct BillboardStorage {
    GLuint vao = 0;
    std::array<GLuint, kRingFrames> buffers{};
    std::array<InstanceRecord*, kRingFrames> mapped{};
    std::array<GLuint, kRingFrames> history_buffers{};
    std::array<HistoryRecord*, kRingFrames> history_mapped{};

    ~BillboardStorage() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        for (std::size_t ring = 0; ring < kRingFrames; ++ring) {
            if (buffers[ring]) {
                glBindBuffer(GL_ARRAY_BUFFER, buffers[ring]);
                if (mapped[ring])
                    glUnmapBuffer(GL_ARRAY_BUFFER);
                glDeleteBuffers(1, &buffers[ring]);
            }
            if (history_buffers[ring]) {
                glBindBuffer(GL_ARRAY_BUFFER, history_buffers[ring]);
                if (history_mapped[ring])
                    glUnmapBuffer(GL_ARRAY_BUFFER);
                glDeleteBuffers(1, &history_buffers[ring]);
            }
        }
    }
};

auto& billboards() {
    static thread_local ResourcePool<ResourceKind::Geometry, BillboardStorage> pool;
    return pool;
}
// Direct hosts may supply a single texel of linear colour for the depth
// sample. Both that and the pipeline depth texture use floating samplers.
bool valid_sample(const Gl::TextureBinding& binding, GLuint color) {
    if (binding.image == color || !glIsTexture(binding.image))
        return false;
    GLint dimension = 0;
    glGetTextureParameteriv(binding.image, GL_TEXTURE_TARGET, &dimension);
    if (static_cast<GLenum>(dimension) != binding.target)
        return false;
    const auto property = [&](GLenum key) {
        GLint value = 0;
        glGetTextureLevelParameteriv(binding.image, 0, key, &value);
        return value;
    };
    if (property(GL_TEXTURE_WIDTH) <= 0 ||
        (binding.target == GL_TEXTURE_2D_ARRAY && property(GL_TEXTURE_DEPTH) < 4))
        return false;
    const auto type = property(GL_TEXTURE_RED_TYPE);
    return type == GL_FLOAT || type == GL_UNSIGNED_NORMALIZED || type == GL_SIGNED_NORMALIZED ||
           property(GL_TEXTURE_DEPTH_SIZE) > 0;
}

bool valid_motion_target(GLuint image,
                         GLuint color,
                         Extent extent,
                         std::span<const Gl::TextureBinding> inputs) {
    if (!image || image == color || !glIsTexture(image))
        return false;
    for (const auto& binding : inputs) {
        if (binding.image == image)
            return false;
    }
    GLint dimension = 0;
    glGetTextureParameteriv(image, GL_TEXTURE_TARGET, &dimension);
    if (static_cast<GLenum>(dimension) != GL_TEXTURE_2D)
        return false;
    GLint width = 0, height = 0, format = 0;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    return width == static_cast<GLint>(extent.width) &&
           height == static_cast<GLint>(extent.height) && format == GL_RG16F;
}

// Temporarily attaches the render-sized RG16F motion image to COLOR_ATTACHMENT1
// without blending so surviving particle fragments emit unblended velocity.
class ParticleMotionAttachment {
public:
    ParticleMotionAttachment(GLuint framebuffer, GLuint motion_image)
        : framebuffer_(framebuffer)
        , active_(framebuffer != 0 && motion_image != 0) {
        if (!active_)
            return;
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, motion_image, 0);
        constexpr std::array<GLenum, 2> buffers{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
        glDisablei(GL_BLEND, 1);
        glColorMaski(1, GL_TRUE, GL_TRUE, GL_FALSE, GL_FALSE);
    }
    ParticleMotionAttachment(const ParticleMotionAttachment&) = delete;
    ParticleMotionAttachment& operator=(const ParticleMotionAttachment&) = delete;
    ~ParticleMotionAttachment() {
        if (!active_)
            return;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
        constexpr GLenum single = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &single);
        glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }

private:
    GLuint framebuffer_ = 0;
    bool active_ = false;
};

} // namespace

ParticleBuffers::~ParticleBuffers() {
    reset();
}

void ParticleBuffers::reset() {
    if (auto* device = PassResources::owner(handle_))
        device->release(std::exchange(handle_, {}));
    if (handle_)
        billboards().retire(std::exchange(handle_, {}));
    kept_ = {};
    kept_history_ = {};
    mappings_ = {};
    history_mappings_ = {};
}

u32 ParticleBuffers::vao() const {
    const auto* storage = billboards().find(handle_);
    return storage ? storage->vao : 0;
}

u32 ParticleBuffers::instance_buffer(std::size_t ring) const {
    const auto* storage = billboards().find(handle_);
    return storage ? storage->buffers.at(ring) : 0;
}

u32 ParticleBuffers::history_buffer(std::size_t ring) const {
    const auto* storage = billboards().find(handle_);
    return storage ? storage->history_buffers.at(ring) : 0;
}

void ParticleBuffers::publish(std::size_t ring, std::size_t count) const {
    auto* device = PassResources::owner(handle_);
    if (device && count && ring < kRingFrames && count <= kMaxInstances)
        device->write(handle_,
                      ring,
                      std::span<const ParticleInstance>(mappings_[ring], count),
                      std::span<const ParticleMotionHistory>(history_mappings_[ring], count));
}

void ParticleBuffers::init() {
    reset();
    if (auto* device = PassResources::current()) {
        handle_ = device->create_stream();
        if (!handle_)
            return;
        kept_.resize(kRingFrames * kMaxInstances);
        kept_history_.resize(kRingFrames * kMaxInstances);
        for (std::size_t ring = 0; ring < kRingFrames; ++ring) {
            mappings_[ring] = &kept_[ring * kMaxInstances];
            history_mappings_[ring] = &kept_history_[ring * kMaxInstances];
        }
        history_allocations_ += kRingFrames;
        return;
    }
    auto next = std::make_unique<BillboardStorage>();
    auto& vao = next->vao;
    auto& buffers = next->buffers;
    auto& history_buffers = next->history_buffers;
    glGenVertexArrays(1, &vao);

    glBindVertexArray(vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, vao, "particles.vao");

    const GLbitfield storage_flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    const GLsizeiptr bytes = static_cast<GLsizeiptr>(kMaxInstances * sizeof(InstanceRecord));
    const GLsizeiptr history_bytes = static_cast<GLsizeiptr>(kMaxInstances * sizeof(HistoryRecord));

    for (std::size_t ring = 0; ring < kRingFrames; ++ring) {
        glGenBuffers(1, &buffers[ring]);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[ring]);
        glBufferStorage(GL_ARRAY_BUFFER, bytes, nullptr, storage_flags);
        next->mapped[ring] = static_cast<InstanceRecord*>(
            glMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, storage_flags));
        Gl::label_gl_object(
            GL_BUFFER, buffers[ring], "particles.instances." + std::to_string(ring));

        glGenBuffers(1, &history_buffers[ring]);
        glBindBuffer(GL_ARRAY_BUFFER, history_buffers[ring]);
        glBufferStorage(GL_ARRAY_BUFFER, history_bytes, nullptr, storage_flags);
        next->history_mapped[ring] = static_cast<HistoryRecord*>(
            glMapBufferRange(GL_ARRAY_BUFFER, 0, history_bytes, storage_flags));
        Gl::label_gl_object(
            GL_BUFFER, history_buffers[ring], "particles.history." + std::to_string(ring));
        if (next->history_mapped[ring])
            ++history_allocations_;
    }

    // Bind ring slot 0's layout into the VAO; execute rebinds the live ring
    // slot's buffer to binding point 0 before drawing (same VAO, swapped VBO).
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glVertexBindingDivisor(0, 1); // one record per instance

    // location 0: pos (vec3)
    glEnableVertexAttribArray(0);
    glVertexAttribFormat(0, 3, GL_FLOAT, GL_FALSE, offsetof(InstanceRecord, pos));
    glVertexAttribBinding(0, 0);
    // location 1: size (float)
    glEnableVertexAttribArray(1);
    glVertexAttribFormat(1, 1, GL_FLOAT, GL_FALSE, offsetof(InstanceRecord, size));
    glVertexAttribBinding(1, 0);
    // location 2: color (rgba8 normalized)
    glEnableVertexAttribArray(2);
    glVertexAttribFormat(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(InstanceRecord, color));
    glVertexAttribBinding(2, 0);
    // location 3: atlas layer, rotation and streak as one 32-bit word. D3D12 cannot
    // fetch the trailing bytes directly, and a layered driver would convert the
    // whole buffer for each draw. The shader unpacks the word; rotation code -128
    // tags radial ambient dust, ordinary rotation uses [-127, 127].
    static_assert(offsetof(InstanceRecord, atlas_layer) == 20 &&
                  offsetof(InstanceRecord, rotation) == 22 &&
                  offsetof(InstanceRecord, streak) == 23);
    glEnableVertexAttribArray(3);
    glVertexAttribIFormat(3, 1, GL_UNSIGNED_INT, offsetof(InstanceRecord, atlas_layer));
    glVertexAttribBinding(3, 0);
    glBindVertexBuffer(0, buffers[0], 0, sizeof(InstanceRecord));

    // Binding 1 carries per-instance previous world position and history validity.
    glBindBuffer(GL_ARRAY_BUFFER, history_buffers[0]);
    glVertexBindingDivisor(1, 1);
    glEnableVertexAttribArray(7);
    glVertexAttribFormat(7, 4, GL_FLOAT, GL_FALSE, offsetof(HistoryRecord, prev_pos));
    glVertexAttribBinding(7, 1);
    glBindVertexBuffer(1, history_buffers[0], 0, sizeof(HistoryRecord));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    // A mapping backed by an owned buffer cannot outlive its VAO generation.
    if (!vao && (buffers[0] || buffers[1] || history_buffers[0] || history_buffers[1]))
        return;
    const auto mappings = next->mapped;
    const auto history_mappings = next->history_mapped;
    const auto name = vao;
    handle_ = billboards().insert(name, std::move(next));
    mappings_ = mappings;
    history_mappings_ = history_mappings;
}

void apply_particle_blend(bool mark_coverage) {
    if (without_opengl())
        return; // Each draw brings its own blending.
    // Premultiplied source over the scene scaled by one minus source alpha. The
    // lit target is float, so a negative dust alpha brightens without clamping.
    // Every surviving billboard fragment covers the dome, even when additive
    // blending needs zero source alpha. External targets retain their own alpha.
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, mark_coverage ? GL_ZERO : GL_ONE);
}

bool Gl::draw_particles(const ParticleDraw& draw, std::span<const TextureBinding> inputs) {
    const auto* storage = billboards().find(draw.geometry);
    const auto target = Resources::name(draw.resources, draw.target);
    Extent extent{};
    GLuint color = 0;
    if (inputs.size() != draw.textures.size() || !storage || draw.ring >= kRingFrames ||
        !storage->mapped[draw.ring] || !storage->buffers[draw.ring] ||
        !storage->history_mapped[draw.ring] || !storage->history_buffers[draw.ring] ||
        !draw.count || draw.count > kMaxInstances || !color_attachment(target, 0, extent, color) ||
        extent.width != draw.extent.width || extent.height != draw.extent.height ||
        !inputs[0].image ||
        (GBufferDiagnosticCapture::Current() &&
         (!draw.diagnostic_source || draw.diagnostic_source->handle() != draw.program)))
        return false;
    const bool dust_lighting = inputs[1].image != 0;
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        const auto& binding = inputs[index];
        if (binding.unit != index || (index && (binding.image != 0) != dust_lighting))
            return false;
        if (binding.image && !valid_sample(binding, color))
            return false;
    }
    GLuint motion_image = 0;
    if (draw.motion_target) {
        motion_image =
            Resources::sampled_name(draw.resources, draw.motion_target, ViewDimension::Image2D);
        if (!valid_motion_target(motion_image, color, extent, inputs))
            return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(0, 0, static_cast<GLsizei>(extent.width), static_cast<GLsizei>(extent.height));
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDepthFunc(GL_GEQUAL);
    glEnable(GL_BLEND);
    apply_particle_blend(draw.target == draw.resources.fbo("lighting_fbo"));
    if (draw.cull_enabled)
        glDisable(GL_CULL_FACE);

    ParticleMotionAttachment motion_attachment(target, motion_image);
    auto program = draw.program;
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        diagnostic_attachment.emplace(target, color, DiagnosticExtent{extent.width, extent.height});
        program = capture->variant(draw.diagnostic_source, false)->handle();
    }
    bind_program(program);
    draw.write(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, inputs[0].image);
    if (dust_lighting) {
        const std::array textures{inputs[1].image, inputs[2].image, inputs[3].image};
        glBindTextures(1, static_cast<GLsizei>(textures.size()), textures.data());
    }

    glBindVertexArray(storage->vao);
    PreserveReplayObject(ReplayObjectKind::VertexArray, storage->vao);
    glBindVertexBuffer(0, storage->buffers[draw.ring], 0, sizeof(InstanceRecord));
    glBindVertexBuffer(1, storage->history_buffers[draw.ring], 0, sizeof(HistoryRecord));
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        // All emitter kinds share this original batch, not separate emitter draws.
        // The generated quad has four vertices; instance data remains in the live ring.
        capture->write_current({.mesh_path = {},
                                .shader_variant = "magical_particles",
                                .chunk = {},
                                .lod = 0,
                                .ownership = DiagnosticOwnership::Live,
                                .pass = DiagnosticPass::Forward,
                                .provenance = DiagnosticProvenance::Mesh,
                                .generated_mesh = "particles/instanced-billboards"});
    }
    const bool geometry_points = draw.topology == ParticleTopology::GeometryPoints;
    Luminumbra::Rendering::AttributedGl::Submit(glDrawArraysInstanced,
                                                geometry_points ? GLenum{GL_POINTS}
                                                                : GLenum{GL_TRIANGLE_STRIP},
                                                0,
                                                geometry_points ? 1 : 4,
                                                static_cast<GLsizei>(draw.count));
    glBindVertexArray(0);

    glBindTextures(0, dust_lighting ? 4 : 1, nullptr);
    if (draw.cull_enabled) {
        glEnable(GL_CULL_FACE);
    }
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GREATER);
    return true;
}

} // namespace Luminumbra::Rendering::Rhi
