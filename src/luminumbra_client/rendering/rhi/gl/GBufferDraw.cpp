#include "../GBufferDraw.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../GBuffer.h"
#include "../../Mesh.h"
#include "../../PassShaderLayouts.h"
#include "../../RenderContext.h"
#include "../../passes/StaticDrawPass.h"
#include "../DrawResources.h"
#include "../Program.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "core/Log.h"

#include <array>
#include <glad/glad.h>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Rendering {
Rhi::GBufferSamples RenderContext::gbuffer_samples(RenderResourceRegistry& resources) const {
    using Rhi::Gl::Resources;
    const auto array = [&](const char* label, TextureHandle image) {
        return Resources::import_texture(resources, label, image.id, Rhi::ViewDimension::Array2D);
    };
    return {Resources::import_texture(resources, "material_lut", material_lut.id),
            array("terrain_textures", terrain_textures),
            array("terrain_normals", terrain_normals),
            array("skinned_textures", skinned_textures),
            array("terrain_roughness", terrain_roughness)};
}

namespace Rhi {
namespace {
using Gl::Resources;
constexpr std::array<GLenum, 6> outputs{GL_COLOR_ATTACHMENT0,
                                        GL_COLOR_ATTACHMENT1,
                                        GL_COLOR_ATTACHMENT2,
                                        GL_COLOR_ATTACHMENT3,
                                        GL_COLOR_ATTACHMENT4,
                                        GL_COLOR_ATTACHMENT5};

struct Attachment {
    const char* key;
    const char* label;
    u32 GBuffer::*alias;
    GLenum point, storage, format, type;
};
constexpr auto attachments = std::to_array<Attachment>({
    {"gbuffer_position",
     "gbuffer.position",
     &GBuffer::position_texture,
     GL_COLOR_ATTACHMENT0,
     GL_RGB16F,
     GL_RGB,
     GL_FLOAT},
    {"gbuffer_normal",
     "gbuffer.normal_material",
     &GBuffer::normal_texture,
     GL_COLOR_ATTACHMENT1,
     GL_RGBA8,
     GL_RGBA,
     GL_UNSIGNED_BYTE},
    {"gbuffer_albedo",
     "gbuffer.albedo_roughness",
     &GBuffer::albedo_texture,
     GL_COLOR_ATTACHMENT2,
     GL_RGBA8,
     GL_RGBA,
     GL_UNSIGNED_BYTE},
    {"gbuffer_material",
     "gbuffer.metallic_ao",
     &GBuffer::material_texture,
     GL_COLOR_ATTACHMENT3,
     GL_RG16F,
     GL_RG,
     GL_FLOAT},
    {"gbuffer_motion",
     "gbuffer.motion_vectors",
     &GBuffer::motion_vector_texture,
     GL_COLOR_ATTACHMENT4,
     GL_RG16F,
     GL_RG,
     GL_FLOAT},
    {"gbuffer_depth",
     "gbuffer.depth",
     &GBuffer::depth_texture,
     GL_DEPTH_ATTACHMENT,
     GL_DEPTH_COMPONENT32F,
     GL_DEPTH_COMPONENT,
     GL_FLOAT},
    {"gbuffer_authored",
     "gbuffer.authored_emission",
     &GBuffer::authored_texture,
     GL_COLOR_ATTACHMENT5,
     GL_RGBA16F,
     GL_RGBA,
     GL_FLOAT},
});

GLenum storage_format(const Attachment& image, bool authored) {
    // Authored views can exceed binary16's finite position range.
    return authored && image.alias == &GBuffer::position_texture ? GL_RGB32F : image.storage;
}

using Images = std::array<GLuint, 5>;
bool resolve(const RenderResourceRegistry& resources,
             const GBufferSamples& samples,
             Images& images) {
    const std::array handles{samples.material,
                             samples.terrain,
                             samples.normals,
                             samples.skin ? samples.skin : samples.terrain,
                             samples.roughness ? samples.roughness : samples.terrain};
    for (std::size_t unit = 0; unit < handles.size(); ++unit) {
        if (!handles[unit])
            continue;
        const auto name = Resources::sampled_name(
            resources, handles[unit], unit == 0 ? ViewDimension::Image2D : ViewDimension::Array2D);
        if (!name || !glIsTexture(name))
            return false;
        GLint target = 0;
        glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &target);
        if (target != (unit == 0 ? GL_TEXTURE_2D : GL_TEXTURE_2D_ARRAY))
            return false;
        for (const auto& image : attachments)
            if (name == Resources::texture_name(resources, image.key))
                return false;
        images[unit] = name;
    }
    return true;
}

bool valid_layout(const GBufferProgram& command) {
    if (!Gl::program_name(command.program))
        return false;
    const auto* actual = declared_layout(command.program);
    // Diagnostic variants are compiled by their capture scope and have no
    // independent sampler declaration.
    if (!actual)
        return command.diagnostic;
    const auto* expected = FindPassExpectedLayout(
        command.producer == GBufferProducer::Skinned ? "gbuffer_skinned" : "gbuffer_geometry");
    if (!expected || actual->pass_name != expected->pass_name ||
        actual->samplers.size() != expected->samplers.size())
        return false;
    for (std::size_t i = 0; i < expected->samplers.size(); ++i) {
        const auto& a = actual->samplers[i];
        const auto& b = expected->samplers[i];
        if (a.name != b.name || a.type != b.type || a.unit != b.unit)
            return false;
    }
    return true;
}
} // namespace

void create_gbuffer(GBuffer& gbuffer,
                    RenderResourceRegistry& registry,
                    Extent extent,
                    bool authored) {
    if (gbuffer.target || !extent.width || !extent.height)
        return;
    GBuffer pending;
    pending.owner = &registry;
    FboDesc fbo;
    fbo.debug_label = "gbuffer.fbo";
    fbo.draw_buffers.assign(outputs.begin(), outputs.begin() + (authored ? 6 : 5));
    static_assert(attachments.size() == pending.images.size());
    auto& created = pending.images;
    for (std::size_t i = 0; i < (authored ? 7u : 6u); ++i) {
        const auto& image = attachments[i];
        TextureDesc desc;
        desc.width = extent.width;
        desc.height = extent.height;
        desc.internal_format = storage_format(image, authored);
        desc.format = image.format;
        desc.type = image.type;
        desc.min_filter = desc.mag_filter = GL_NEAREST;
        desc.debug_label = image.label;
        if (image.point == GL_DEPTH_ATTACHMENT) {
            desc.wrap_s = desc.wrap_t = GL_CLAMP_TO_BORDER;
            desc.has_border_color = true; // cleared sky depth, zero border
            desc.expected_layout = "depth_attachment";
        }
        created[i] = registry.create_texture(image.key, desc);
        if (!created[i]) {
            destroy_gbuffer(pending, registry);
            return;
        }
        publish_texture(registry, created[i], pending.*image.alias);
        fbo.attachments.push_back({image.point, image.key});
    }
    pending.target = registry.create_fbo("gbuffer_fbo", fbo);
    pending.fbo_id = Resources::name(registry, pending.target);
    if (!pending.fbo_id) {
        destroy_gbuffer(pending, registry);
        LUMINUMBRA_CORE_ERROR("G-Buffer FBO not complete!");
        return;
    }
    gbuffer = pending;
}

void destroy_gbuffer(GBuffer& gbuffer, RenderResourceRegistry& registry) {
    if (gbuffer.owner != &registry)
        return;
    // Retiring a stale snapshot must never release a replacement group.
    if (gbuffer.target)
        (void)registry.release(gbuffer.target);
    for (const auto image : gbuffer.images)
        if (image)
            (void)registry.release(image);
    gbuffer = {};
}

bool Gl::begin_gbuffer(const GBufferBegin& command) {
    const auto& [resources, target, extent, authored, samples] = command;
    const auto fbo = Resources::name(resources, target);
    if (!fbo || target != resources.fbo("gbuffer_fbo") || !resources.owns_fbo("gbuffer_fbo") ||
        !glIsFramebuffer(fbo) ||
        glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    for (const auto& image : attachments) {
        if (!authored && image.point == GL_COLOR_ATTACHMENT5)
            continue;
        GLint attached = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            fbo, image.point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attached);
        const auto* desc = resources.owned_texture_desc(image.key);
        if (!desc || desc->width != extent.width || desc->height != extent.height ||
            desc->internal_format != storage_format(image, authored) || !attached ||
            Resources::texture_name(resources, image.key) != static_cast<GLuint>(attached))
            return false;
    }
    Images images{};
    if (!resolve(resources, samples, images))
        return false;

    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, fbo);
    // Plant/decal stages narrow the draw buffers. Restore motion and the
    // optional authored output before clearing any attachment.
    glDrawBuffers(authored ? 6 : 5, outputs.data());
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glClearDepth(0.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    return true;
}

bool Gl::bind_gbuffer(const GBufferProgram& command) {
    // The immediately preceding begin owns the framebuffer and depth policy.
    Images images{};
    const auto& stage = command.stage;
    if (!stage.target || stage.target != stage.resources.fbo("gbuffer_fbo") ||
        !valid_layout(command) || !resolve(stage.resources, stage.samples, images))
        return false;
    bind_program(command.program);
    // Unit 3 must remain an array even for terrain. Units 5 and 6 are
    // inherited static-only samplers with explicit shader bindings.
    constexpr std::array names{"u_materialLUT",
                               "u_terrainTextures",
                               "u_terrainNormals",
                               "u_skinnedTextures",
                               "u_terrainRoughness"};
    for (unsigned unit = 0; unit < images.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(unit == 0 ? GL_TEXTURE_2D : GL_TEXTURE_2D_ARRAY, images[unit]);
        set_uniform(command.program, names[unit], static_cast<int>(unit));
    }
    return true;
}

namespace {
struct PaletteStorage {
    GLuint name = 0;
    ~PaletteStorage() {
        if (name)
            glDeleteBuffers(1, &name);
    }
};

auto& palettes() {
    static thread_local ResourcePool<ResourceKind::Buffer, PaletteStorage> pool;
    return pool;
}

GLint64 buffer_size(GLuint buffer) {
    GLint64 bytes = 0;
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &bytes);
    return bytes;
}

// SceneGeometry::upload already checked every index, joint and weight.
// Verify the two byte streams still identify a skinned VAO before writing
// a palette or submitting any indices.
bool valid_skin(Gl::MeshNames mesh, u32 count) {
    if (!mesh.vao || !mesh.ebo || !mesh.vbo || !count ||
        count > static_cast<u32>(std::numeric_limits<GLsizei>::max()))
        return false;
    GLint elements = 0;
    glGetVertexArrayiv(mesh.vao, GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
    if (static_cast<GLuint>(elements) != mesh.ebo ||
        buffer_size(mesh.ebo) != static_cast<GLint64>(count) * 4)
        return false;
    const auto property = [&](GLuint index, GLenum key) {
        GLint value = 0;
        glGetVertexArrayIndexediv(mesh.vao, index, key, &value);
        return value;
    };
    for (const auto index : {3u, 4u}) {
        const auto binding = static_cast<GLuint>(property(index, GL_VERTEX_ATTRIB_BINDING));
        if (!property(index, GL_VERTEX_ATTRIB_ARRAY_ENABLED) ||
            property(index, GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_UNSIGNED_BYTE ||
            property(index, GL_VERTEX_ATTRIB_ARRAY_SIZE) != 4 ||
            property(index, GL_VERTEX_ATTRIB_ARRAY_INTEGER) != (index == 3) ||
            property(index, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED) != (index == 4) ||
            static_cast<GLuint>(property(binding, GL_VERTEX_BINDING_BUFFER)) != mesh.vbo ||
            property(binding, GL_VERTEX_BINDING_STRIDE) != sizeof(SkinnedVertex) ||
            property(binding, GL_VERTEX_BINDING_DIVISOR))
            return false;
        GLint64 offset = 0;
        glGetVertexArrayIndexed64iv(mesh.vao, binding, GL_VERTEX_BINDING_OFFSET, &offset);
        const auto expected =
            index == 3 ? offsetof(SkinnedVertex, joints) : offsetof(SkinnedVertex, weights);
        if (offset + property(index, GL_VERTEX_ATTRIB_RELATIVE_OFFSET) !=
            static_cast<GLint64>(expected))
            return false;
    }
    return true;
}
} // namespace

JointPalette::~JointPalette() {
    reset();
}
void JointPalette::reset() {
    palettes().retire(std::exchange(handle_, {}));
}

u32 JointPalette::inventory_name() const {
    const auto* storage = palettes().find(handle_);
    return storage ? storage->name : 0;
}

void JointPalette::create() {
    // Reserve the LMS2 skeleton limit up front. Publish only complete storage.
    constexpr GLsizeiptr bytes = 256 * sizeof(Mat4);
    auto storage = std::make_unique<PaletteStorage>();
    glGenBuffers(1, &storage->name);
    const auto name = storage->name;
    if (!name)
        return;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage->name);
    Gl::label_gl_object(GL_BUFFER, storage->name, "skinned_mesh.joint_palette");
    glBufferData(GL_SHADER_STORAGE_BUFFER, bytes, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (buffer_size(name) == bytes) {
        const auto handle = palettes().insert(name, std::move(storage));
        if (handle) {
            reset();
            handle_ = handle;
        }
    }
}

bool Gl::draw_skinned(const SkinnedDraw& draw) {
    const auto& pipeline = draw.pipeline;
    const auto& stage = pipeline.stage;
    const auto* storage = palettes().find(draw.palette);
    const auto mesh = Resources::mesh_names(draw.geometry);
    const auto fbo = Resources::name(stage.resources, stage.target);
    if (!storage || !draw.joints || draw.matrices.size() != std::size_t{draw.joints} * 16 || !fbo ||
        stage.target != stage.resources.fbo("gbuffer_fbo") ||
        pipeline.producer != GBufferProducer::Skinned || !valid_layout(pipeline) ||
        !valid_skin(mesh, draw.indices))
        return false;
    GLint bound = 0, active = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
    glGetIntegerv(GL_CURRENT_PROGRAM, &active);
    if (static_cast<GLuint>(bound) != fbo ||
        static_cast<GLuint>(active) != program_name(pipeline.program))
        return false;

    const auto bytes = static_cast<GLsizeiptr>(draw.matrices.size_bytes());
    const auto capacity = buffer_size(storage->name);
    if (bytes > capacity && draw.frozen)
        throw std::logic_error("Replay cannot grow joint storage");
    // Uniform locations belong to this link generation, including diagnostic variants.
    set_uniform(pipeline.program, "model", draw.model);
    set_uniform(pipeline.program, "u_materialId", draw.material);
    set_uniform(pipeline.program, "u_albedo_tint", draw.tint);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage->name);
    if (bytes > capacity) {
        glBufferData(GL_SHADER_STORAGE_BUFFER, bytes, draw.matrices.data(), GL_DYNAMIC_DRAW);
        if (buffer_size(storage->name) != bytes)
            return false;
    } else {
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, draw.matrices.data());
    }
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, storage->name);
    glBindVertexArray(mesh.vao);
    draw.identity(pipeline.program);
    AttributedGl::Submit(glDrawElements,
                         GLenum{GL_TRIANGLES},
                         static_cast<GLsizei>(draw.indices),
                         GLenum{GL_UNSIGNED_INT},
                         nullptr);
    glBindVertexArray(0);
    return true;
}

void finish_skinned() {
    // Leave the indexed slot live as before. Only the generic binding is cleared.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void GBufferCaller::save(const GBuffer& target, bool cull) {
    original_ = target.fbo_id;
    cull_ = cull;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao_);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_);
}

void GBufferCaller::restore(const GBuffer& target) const noexcept {
    const auto current = [&](int saved) {
        const auto name = static_cast<GLuint>(saved);
        return original_ && name == original_ ? target.fbo_id : name;
    };
    glBindVertexArray(static_cast<GLuint>(vao_));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current(draw_));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, current(read_));
    if (cull_)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
}

StaticCallerState authored_caller(const GBuffer& target) {
    return {.depth = {.function = GL_GREATER, .write_mask = GL_TRUE, .test_enabled = GL_TRUE},
            .draw_framebuffer = target.fbo_id};
}

void finish_terrain() {
    glBindVertexArray(0);
}
void finish_gbuffer() {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
} // namespace Rhi
} // namespace Luminumbra::Rendering
