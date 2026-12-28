#include "../GBufferDraw.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../GBuffer.h"
#include "../../ImpostorBake.h"
#include "../../InstanceCulling.h"
#include "../../Mesh.h"
#include "../../PassShaderLayouts.h"
#include "../../RenderContext.h"
#include "../../RenderInputs.h"
#include "../../passes/PassUniformLocations.h"
#include "../../passes/StaticDrawPass.h"
#include "../DrawResources.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../Program.h"
#include "../SceneDraw.h"
#include "Compute.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "core/Log.h"
#include "rendering/TreeAtlas.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glm/gtc/type_ptr.hpp>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Rendering {
Rhi::GBufferSamples RenderContext::gbuffer_samples(RenderResourceRegistry& resources) const {
    if (registry != &resources)
        return {};
    return {material_lut, terrain_textures, terrain_normals, skinned_textures, terrain_roughness};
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
    AttachmentAspect aspect;
    StorageFormat storage;
};
constexpr auto attachments = std::to_array<Attachment>({
    {"gbuffer_position", "gbuffer.position", AttachmentAspect::Color0, StorageFormat::RGB16F},
    {"gbuffer_normal",
     "gbuffer.normal_material",
     AttachmentAspect::Color1,
     StorageFormat::RGBA8Unorm},
    {"gbuffer_albedo",
     "gbuffer.albedo_roughness",
     AttachmentAspect::Color2,
     StorageFormat::RGBA8Unorm},
    {"gbuffer_material", "gbuffer.metallic_ao", AttachmentAspect::Color3, StorageFormat::RG16F},
    {"gbuffer_motion", "gbuffer.motion_vectors", AttachmentAspect::Color4, StorageFormat::RG16F},
    {"gbuffer_depth", "gbuffer.depth", AttachmentAspect::Depth, StorageFormat::Depth32F},
    {"gbuffer_authored",
     "gbuffer.authored_emission",
     AttachmentAspect::Color5,
     StorageFormat::RGBA16F},
});

StorageFormat storage_format(const Attachment& image, bool authored) {
    // Authored views can exceed binary16's finite position range.
    return authored && image.aspect == AttachmentAspect::Color0 ? StorageFormat::RGB32F
                                                                : image.storage;
}

bool bound_target(const GBufferBegin& stage) {
    const auto target = Resources::name(stage.resources, stage.target);
    GLint bound = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
    return target && static_cast<GLuint>(bound) == target &&
           stage.target == stage.resources.fbo("gbuffer_fbo");
}

bool sampleable(GLuint name, GLenum dimension) {
    if (!name || !glIsTexture(name))
        return false;
    GLint target = 0;
    glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &target);
    return static_cast<GLenum>(target) == dimension;
}

GLint atlas_side(GLuint image, StorageFormat* storage = nullptr) {
    if (!sampleable(image, GL_TEXTURE_2D))
        return 0;
    GLint width = 0, height = 0, format = 0;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    if (width != height || (format != GL_RGBA8 && format != GL_COMPRESSED_RGBA_BPTC_UNORM))
        return 0;
    if (storage)
        *storage = format == GL_RGBA8 ? StorageFormat::RGBA8Unorm : StorageFormat::BC7Unorm;
    return width;
}

bool model_array(GLuint name, bool albedo) {
    if (!sampleable(name, GL_TEXTURE_2D_ARRAY))
        return false;
    GLint format = 0;
    glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    return format == GL_RGBA8 || format == GL_COMPRESSED_RGBA_BPTC_UNORM ||
           (!albedo && format == GL_COMPRESSED_RG_RGTC2) ||
           (albedo && (format == GL_SRGB8_ALPHA8 || format == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM));
}

bool feedback(const RenderResourceRegistry& resources, GLuint name) {
    for (const auto& image : attachments)
        if (name == Resources::texture_name(resources, image.key))
            return true;
    return false;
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
        if (!sampleable(name, unit == 0 ? GL_TEXTURE_2D : GL_TEXTURE_2D_ARRAY) ||
            feedback(resources, name))
            return false;
        images[unit] = name;
    }
    return true;
}

bool valid_layout(ProgramHandle program, bool diagnostic, const char* layout) {
    if (!Gl::program_name(program))
        return false;
    const auto* actual = declared_layout(program);
    // Diagnostic variants are compiled by their capture scope and have no
    // independent sampler declaration.
    if (!actual)
        return diagnostic;
    const auto* expected = FindPassExpectedLayout(layout);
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

bool valid_layout(const GBufferProgram& command) {
    const char* layout = command.producer == GBufferProducer::Static    ? "gbuffer_static"
                         : command.producer == GBufferProducer::Skinned ? "gbuffer_skinned"
                                                                        : "gbuffer_geometry";
    return valid_layout(command.program, command.diagnostic, layout);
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
    static_assert(attachments.size() == pending.images.size());
    auto& created = pending.images;
    for (std::size_t i = 0; i < (authored ? 7u : 6u); ++i) {
        const auto& image = attachments[i];
        TextureDesc desc;
        desc.width = extent.width;
        desc.height = extent.height;
        desc.format = storage_format(image, authored);
        desc.min_filter = desc.mag_filter = SamplerFilter::Nearest;
        desc.debug_label = image.label;
        if (image.aspect == AttachmentAspect::Color4)
            desc.lifetime = ResourceLifetime::History;
        if (image.aspect == AttachmentAspect::Depth) {
            desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToBorder;
            desc.has_border_color = true; // cleared sky depth, zero border
            desc.expected_layout = "depth_attachment";
        } else {
            fbo.draw_buffers.push_back(image.aspect);
        }
        created[i] = registry.create_texture(image.key, desc);
        if (!created[i]) {
            destroy_gbuffer(pending, registry);
            return;
        }
        fbo.attachments.push_back({image.aspect, image.key});
    }
    pending.target = registry.create_fbo("gbuffer_fbo", fbo);
    if (!pending.target) {
        destroy_gbuffer(pending, registry);
        LUMINUMBRA_CORE_ERROR("G-Buffer FBO not complete!");
        return;
    }
    gbuffer = pending;
}

void refresh_gbuffer(GBuffer& gbuffer, RenderResourceRegistry& registry) {
    if (gbuffer.owner != &registry)
        return;
    gbuffer.target = registry.fbo("gbuffer_fbo");
    gbuffer.images = {};
    for (std::size_t i = 0; i < attachments.size(); ++i) {
        const auto& image = attachments[i];
        if (!registry.owns_texture(image.key))
            continue;
        gbuffer.images[i] = registry.texture(image.key);
    }
}

bool resize_gbuffer(GBuffer& gbuffer, RenderResourceRegistry& registry, Extent extent) {
    if (gbuffer.owner != &registry || !registry.valid(gbuffer.target))
        return false;
    std::array<RenderResourceRegistry::TargetExtent, attachments.size()> extents{};
    const auto count = gbuffer.authored() ? attachments.size() : attachments.size() - 1;
    for (std::size_t i = 0; i < count; ++i)
        extents[i] = {attachments[i].key, extent.width, extent.height};
    if (!registry.replace_targets(std::span(extents).first(count)))
        return false;
    refresh_gbuffer(gbuffer, registry);
    return true;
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
        if (!authored && image.aspect == AttachmentAspect::Color5)
            continue;
        GLint attached = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            fbo, attachment_point(image.aspect), GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attached);
        const auto* desc = resources.owned_texture_desc(image.key);
        if (!desc || desc->width != extent.width || desc->height != extent.height ||
            desc->format != storage_format(image, authored) || !attached ||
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
    std::array<GLuint, 3> models{};
    if (command.producer == GBufferProducer::Static) {
        if (!bound_target(stage))
            return false;
        const std::array handles{
            command.models.albedo, command.models.normal, command.models.surface};
        for (std::size_t i = 0; i < models.size(); ++i) {
            if (!handles[i])
                continue;
            models[i] =
                Resources::sampled_name(stage.resources, handles[i], ViewDimension::Array2D);
            if (!model_array(models[i], i == 0) || feedback(stage.resources, models[i]))
                return false;
        }
    }
    bind_program(command.program);
    // Unit 3 must remain an array even for terrain. Units 5 and 6 are
    // inherited static-only samplers with explicit shader bindings.
    constexpr std::array names{"u_materialLUT",
                               "u_terrainTextures",
                               "u_terrainNormals",
                               "u_skinnedTextures",
                               "u_terrainRoughness"};
    for (unsigned unit = 0; unit < images.size(); ++unit) {
        if (unit == 4 && command.producer == GBufferProducer::Static) {
            // Preserve the legacy order and the active roughness unit on an empty frame.
            glActiveTexture(GL_TEXTURE5);
            glBindTexture(GL_TEXTURE_2D_ARRAY, models[1] ? models[1] : images[2]);
            glActiveTexture(GL_TEXTURE6);
            glBindTexture(GL_TEXTURE_2D_ARRAY, models[2] ? models[2] : images[1]);
        }
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(unit == 0 ? GL_TEXTURE_2D : GL_TEXTURE_2D_ARRAY, images[unit]);
        set_uniform(command.program, names[unit], static_cast<int>(unit));
    }
    return true;
}

namespace {
struct PoseLocations {
    GLint enabled, model, morph;
};

constexpr std::size_t palette_bytes = 256 * sizeof(Mat4);

// Without a name when there is no OpenGL.
struct PaletteStorage {
    mutable PassParameterCache<ProgramHandle, PoseLocations> locations;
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

// Every run lies inside the element buffer. An empty list is the whole mesh.
bool valid_ranges(std::span<const IndexRange> ranges, u32 indices) {
    return std::ranges::all_of(ranges, [&](const IndexRange& range) {
        return std::uint64_t{range.first} + range.count <= indices;
    });
}

void submit_ranges(std::span<const IndexRange> ranges, u32 indices) {
    const auto submit = [](IndexRange range) {
        if (!range.count)
            return;
        const auto offset = static_cast<std::uintptr_t>(range.first) * sizeof(u32);
        AttributedGl::Submit(glDrawElements,
                             GLenum{GL_TRIANGLES},
                             static_cast<GLsizei>(range.count),
                             GLenum{GL_UNSIGNED_INT},
                             reinterpret_cast<const void*>(offset));
    };
    if (ranges.empty())
        submit({0, indices});
    for (const auto range : ranges)
        submit(range);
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

u64 JointPalette::capacity_bytes() const {
    const auto* storage = palettes().find(handle_);
    if (storage && !storage->name)
        return palette_bytes;
    return storage ? static_cast<u64>(buffer_size(storage->name)) : 0;
}

void JointPalette::create() {
    // Reserve the LMS2 skeleton limit up front. Publish only complete storage.
    constexpr GLsizeiptr bytes = palette_bytes;
    auto storage = std::make_unique<PaletteStorage>();
    if (without_opengl()) {
        // Each draw brings its own joints there, so only the handle counts.
        reset();
        handle_ = palettes().insert(1, std::move(storage));
        return;
    }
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
        !valid_skin(mesh, draw.indices) || !valid_ranges(draw.ranges, draw.indices))
        return false;
    GLint bound = 0, active = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
    glGetIntegerv(GL_CURRENT_PROGRAM, &active);
    if (static_cast<GLuint>(bound) != fbo ||
        static_cast<GLuint>(active) != program_name(pipeline.program))
        return false;

    const auto image = [&](TextureHandle handle) {
        return Resources::sampled_name(stage.resources, handle, ViewDimension::Array2D);
    };
    const auto shared = stage.samples.skin ? stage.samples.skin : stage.samples.terrain;
    const auto albedo = image(draw.maps[0] ? draw.maps[0] : shared);
    if (draw.maps[0]) {
        if (!model_array(albedo, true) ||
            (draw.maps[1] && !model_array(image(draw.maps[1]), false)) ||
            (draw.maps[2] && !model_array(image(draw.maps[2]), false)))
            return false;
        glBindTextureUnit(5, draw.maps[1] ? image(draw.maps[1]) : albedo);
        glBindTextureUnit(6, draw.maps[2] ? image(draw.maps[2]) : albedo);
    }
    if (albedo) // The draw before may have used a page.
        glBindTextureUnit(3, albedo);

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
    const auto* previous =
        draw.entity == entt::null
            ? nullptr
            : stage.resources.motion_history().find(static_cast<u32>(draw.entity),
                                                    draw.geometry,
                                                    draw.skeleton,
                                                    draw.joints,
                                                    draw.frozen);
    const auto& loc = storage->locations.Get(pipeline.program, [&] {
        const auto name = program_name(pipeline.program);
        return PoseLocations{glGetUniformLocation(name, "u_hasPreviousPose"),
                             glGetUniformLocation(name, "u_previousModel"),
                             glGetUniformLocation(name, "u_previousMorphWeights")};
    });
    glUniform1i(loc.enabled, previous != nullptr);
    if (previous) {
        glUniformMatrix4fv(loc.model, 1, GL_FALSE, glm::value_ptr(previous->pose.model));
        glUniform4fv(loc.morph, 1, glm::value_ptr(previous->pose.morph));
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                          1,
                          Resources::palette_history(stage.resources),
                          static_cast<GLintptr>(previous->offset),
                          bytes);
    }
    glBindVertexArray(mesh.vao);
    draw.identity(pipeline.program);
    submit_ranges(draw.ranges, draw.indices);
    if (previous)
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindVertexArray(0);
    return true;
}

void finish_skinned() {
    if (without_opengl())
        return;
    // Leave the indexed slot live as before. Only the generic binding is cleared.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

namespace {
bool valid_surface_layout(GLuint program) {
    constexpr std::array<std::pair<const char*, GLint>, 4> inputs{
        {{"aTint", 7}, {"aPropVariation", 9}, {"aPropStory", 10}, {"aPropMarks", 11}}};
    constexpr GLenum properties[]{GL_LOCATION, GL_TYPE, GL_ARRAY_SIZE};
    for (const auto& [name, location] : inputs) {
        const auto index = glGetProgramResourceIndex(program, GL_PROGRAM_INPUT, name);
        if (index == GL_INVALID_INDEX)
            return false;
        GLint values[3]{};
        glGetProgramResourceiv(program, GL_PROGRAM_INPUT, index, 3, properties, 3, nullptr, values);
        const GLint expected = location >= 10 ? GL_FLOAT_VEC4 : GL_FLOAT_VEC3;
        if (values[0] != location || values[1] != expected || values[2] != 1)
            return false;
    }
    return true;
}

struct BatchLocations {
    GLint material, albedo, normal, alpha, normals_bound, surface, two_sided, metallic, wind,
        has_wind, flat, leaf, kit, base_factor, emission, cutoff, previous_model, leaf_light;
    bool valid_surface;
};

// The GL loader targets core 4.5. Resolve the optional count entry point
// once per instance stream, never across context recreation.
using DrawCount = void(GLAPIENTRY*)(GLenum, GLenum, const void*, GLintptr, GLsizei, GLsizei);

DrawCount resolve_draw_count() {
    if (!glfwGetCurrentContext())
        return nullptr;
    if (glfwExtensionSupported("GL_ARB_indirect_parameters") == GLFW_TRUE) {
        if (auto proc = glfwGetProcAddress("glMultiDrawElementsIndirectCountARB"))
            return reinterpret_cast<DrawCount>(proc);
    }
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if (major > 4 || (major == 4 && minor >= 6))
        return reinterpret_cast<DrawCount>(glfwGetProcAddress("glMultiDrawElementsIndirectCount"));
    return nullptr;
}

struct IndirectStreams {
    GLuint items = 0, commands = 0, counts = 0;

    bool resolve(const InstanceIndirect& args) {
        if (!args.instances || args.instances > kStaticInstanceCapacity || !args.capacity ||
            args.capacity > args.instances || args.first + args.capacity < args.first ||
            args.first + args.capacity > kStaticPropLodCount * args.instances ||
            args.bin >= kStaticPropLodCount * args.instances)
            return false;
        items = Gl::transitioned_buffer(args.items,
                                        BufferUsage::Vertex,
                                        NextUse::Vertex,
                                        args.instances * sizeof(CullInstance));
        commands = Gl::transitioned_buffer(args.commands,
                                           BufferUsage::Indirect,
                                           NextUse::Indirect,
                                           (args.first + args.capacity) * sizeof(IndexedRange));
        counts = Gl::transitioned_buffer(args.counts,
                                         BufferUsage::Indirect,
                                         NextUse::Indirect,
                                         sizeof(CullCounters) + (args.bin + 1) * sizeof(u32));
        return items && commands && counts;
    }
};

struct InstanceStorage {
    DrawCount counted = without_opengl() ? DrawCount{} : resolve_draw_count();
    GLuint matrices = 0, surfaces = 0, quads = 0, vao = 0;
    mutable PassParameterCache<ProgramHandle, BatchLocations> locations;
    ~InstanceStorage() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        const GLuint buffers[]{matrices, surfaces, quads};
        if (matrices)
            glDeleteBuffers(3, buffers);
    }
};

auto& instance_streams() {
    static thread_local ResourcePool<ResourceKind::Buffer, InstanceStorage> pool;
    return pool;
}

void columns(GLuint first, GLuint count, GLsizei stride, std::size_t offset = 0) {
    for (GLuint i = 0; i < count; ++i) {
        glEnableVertexAttribArray(first + i);
        glVertexAttribPointer(first + i,
                              4,
                              GL_FLOAT,
                              GL_FALSE,
                              stride,
                              reinterpret_cast<const void*>(offset + sizeof(Vec4) * i));
        glVertexAttribDivisor(first + i, 1);
    }
}

bool active_program(ProgramHandle handle) {
    const auto name = Gl::program_name(handle);
    GLint active = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &active);
    return name && static_cast<GLuint>(active) == name;
}

} // namespace

namespace Gl {
DrawCount terrain_count_entry() {
    return resolve_draw_count();
}

// Props, chunk buckets and pooled tiles share the five-word command ABI
// and the four-word statistics prefix before the per-bin counts.
void submit_elements(
    DrawCount counted, GLuint commands, GLuint counts, u32 first, u32 capacity, u32 bin) {
    constexpr GLenum parameter = 0x80EE;
    constexpr GLenum parameter_binding = 0x80EF;
    const auto* offset = reinterpret_cast<const void*>(first * sizeof(IndexedRange));
    const auto limit = static_cast<GLsizei>(capacity);
    GLint saved = 0;
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &saved);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, commands);
    if (counted) {
        GLint old = 0;
        glGetIntegerv(parameter_binding, &old);
        glBindBuffer(parameter, counts);
        const auto counter = static_cast<GLintptr>(sizeof(CullCounters) + bin * sizeof(u32));
        AttributedGl::Submit(counted,
                             GLenum{GL_TRIANGLES},
                             GLenum{GL_UNSIGNED_INT},
                             offset,
                             counter,
                             limit,
                             GLsizei{0});
        glBindBuffer(parameter, static_cast<GLuint>(old));
    } else {
        AttributedGl::Submit(glMultiDrawElementsIndirect,
                             GLenum{GL_TRIANGLES},
                             GLenum{GL_UNSIGNED_INT},
                             offset,
                             limit,
                             GLsizei{0});
    }
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, static_cast<GLuint>(saved));
}
} // namespace Gl

bool Gl::valid_static_mesh(MeshNames mesh, u32 indices) {
    if (!mesh.vao || !mesh.vbo || !mesh.ebo || !indices ||
        indices > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
        buffer_size(mesh.ebo) != static_cast<GLint64>(indices) * 4)
        return false;
    // Static geometry reserves attribute slots 3..15. Never reconfigure an LMS2 palette.
    GLint elements = 0, stride = 0, source = 0;
    glGetVertexArrayiv(mesh.vao, GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
    glGetVertexArrayIndexediv(mesh.vao, 0, GL_VERTEX_BINDING_STRIDE, &stride);
    glGetVertexArrayIndexediv(mesh.vao, 0, GL_VERTEX_BINDING_BUFFER, &source);
    return static_cast<GLuint>(elements) == mesh.ebo && stride == sizeof(Vertex) &&
           static_cast<GLuint>(source) == mesh.vbo;
}

namespace {
bool valid_instances(const InstanceBatch& batch, Gl::MeshNames mesh) {
    return !batch.matrices.empty() && Gl::valid_static_mesh(mesh, batch.indices);
}

template<class T>
void upload(GLuint buffer, std::span<const T> data) {
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(data.size_bytes()), data.data());
}

void draw_indexed(u32 indices, std::size_t count) {
    AttributedGl::Submit(glDrawElementsInstanced,
                         GLenum{GL_TRIANGLES},
                         static_cast<GLsizei>(indices),
                         GLenum{GL_UNSIGNED_INT},
                         nullptr,
                         static_cast<GLsizei>(count));
}

void set_cull(bool enabled) {
    if (enabled)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
}

bool valid_layer(GLuint texture, int layer) {
    if (layer < 0)
        return true;
    if (!texture)
        return false;
    GLint depth = 0;
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_DEPTH, &depth);
    return layer < depth;
}
} // namespace

StaticSamples static_samples(const GBufferPassInput& input) {
    return {input.static_model_texture_array,
            input.static_model_normal_array,
            input.static_model_surface_array};
}

TextureHandle Gl::Resources::adopt_atlas_image(RenderResourceRegistry& registry,
                                               const char* key,
                                               u32& name,
                                               u32 side) {
    TextureDesc desc;
    desc.width = desc.height = side;
    if (static_cast<u32>(atlas_side(name, &desc.format)) != side)
        throw std::invalid_argument("Invalid atlas image");
    const bool packed = desc.format == StorageFormat::BC7Unorm;
    desc.min_filter = packed ? SamplerFilter::LinearMipmapLinear : SamplerFilter::Linear;
    desc.mag_filter = SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToEdge;
    desc.expected_layout = "sampled";
    const auto bytes = RenderResourceRegistry::texture_allocation_bytes(desc, packed ? 32u : 1u);
    if (registry.owns_renderbuffer(key))
        throw std::logic_error("Duplicate impostor atlas image");
    const auto [it, inserted] = registry.m_owned_textures.try_emplace(key);
    if (!inserted)
        throw std::logic_error("Duplicate impostor atlas image");
    try {
        const auto handle = registry.m_table->insert<ResourceKind::Texture>(name);
        it->second = {std::exchange(name, 0), desc, bytes, handle};
        return handle;
    } catch (...) {
        registry.m_owned_textures.erase(it);
        throw;
    }
}

InstanceStreams::~InstanceStreams() {
    reset();
}
void InstanceStreams::reset() {
    instance_streams().retire(std::exchange(handle_, {}));
}

u32 InstanceStreams::inventory_name() const {
    const auto* storage = instance_streams().find(handle_);
    return storage ? storage->matrices : 0;
}

void InstanceStreams::create() {
    auto storage = std::make_unique<InstanceStorage>();
    if (without_opengl()) {
        // Each draw brings its own rows there, so only the handle counts.
        reset();
        handle_ = instance_streams().insert(1, std::move(storage));
        return;
    }
    const auto allocate = [](GLuint& name, std::size_t stride, const char* label) {
        glGenBuffers(1, &name);
        if (!name)
            return false;
        glBindBuffer(GL_ARRAY_BUFFER, name);
        Gl::label_gl_object(GL_BUFFER, name, label);
        const auto bytes = static_cast<GLsizeiptr>(kStaticInstanceCapacity * stride);
        glBufferData(GL_ARRAY_BUFFER, bytes, nullptr, GL_DYNAMIC_DRAW);
        return buffer_size(name) == bytes;
    };
    if (!allocate(storage->matrices, sizeof(Mat4), "static_mesh.instance_matrices") ||
        !allocate(
            storage->surfaces, sizeof(StaticInstanceSurface), "static_mesh.instance_surfaces") ||
        !allocate(storage->quads, sizeof(ImpostorInstance), "tree_impostors.instances")) {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        return;
    }
    glGenVertexArrays(1, &storage->vao);
    if (!storage->vao) {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        return;
    }
    glBindVertexArray(storage->vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, storage->vao, "tree_impostors.vao");
    columns(0, 5, sizeof(ImpostorInstance));
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    const auto name = storage->matrices;
    const auto handle = instance_streams().insert(name, std::move(storage));
    if (handle) {
        reset();
        handle_ = handle;
    }
}

bool Gl::draw_instances(const InstanceDraw& draw) {
    const auto& pipeline = draw.pipeline;
    const auto& batch = draw.batch;
    const auto* storage = instance_streams().find(batch.streams);
    const auto mesh = Resources::mesh_names(batch.geometry);
    const auto* texture = draw.texture;
    IndirectStreams indirect;
    const bool moving = !draw.previous_models.empty();
    if (moving && (draw.indirect || draw.previous_models.size() != batch.matrices.size()))
        return false;
    if (draw.indirect &&
        (draw.split_ids || !batch.matrices.empty() || !indirect.resolve(*draw.indirect)))
        return false;
    if (!storage || pipeline.producer != GBufferProducer::Static || !bound_target(pipeline.stage) ||
        !active_program(pipeline.program) || !valid_layout(pipeline) ||
        !(draw.indirect ? Gl::valid_static_mesh(mesh, batch.indices)
                        : valid_instances(batch, mesh)) ||
        batch.matrices.size() != draw.surfaces.size() || (draw.split_ids && !pipeline.diagnostic))
        return false;
    const auto& samples = pipeline.stage.samples;
    const auto& models = pipeline.models;
    const auto image = [&](TextureHandle handle) {
        return Resources::sampled_name(pipeline.stage.resources, handle, ViewDimension::Array2D);
    };
    // A kit page replaces the shared arrays for its own draw.
    const std::array<TextureHandle, 3> page =
        texture ? texture->maps : std::array<TextureHandle, 3>{};
    const bool own = page[0] || page[1] || page[2];
    const auto source = own       ? page[0]
                        : texture ? models.albedo
                                  : (samples.skin ? samples.skin : samples.terrain);
    const auto normals = models.normal ? models.normal : samples.normals;
    const auto surfaces = models.surface ? models.surface : samples.terrain;
    const auto albedo = image(source);
    if ((source && !albedo) ||
        (texture && (!albedo || !valid_layer(albedo, texture->albedoLayer) ||
                     !valid_layer(image(own ? page[1] : normals), texture->normalLayer) ||
                     !valid_layer(image(own ? page[2] : surfaces), texture->surfaceLayer))) ||
        (own && (!model_array(albedo, true) || !model_array(image(page[1]), false) ||
                 !model_array(image(page[2]), false))))
        return false;

    // Resolve the whole batch layout once per program generation. Diagnostic
    // and reload links have distinct handles even when GL recycles the name.
    const auto& loc = storage->locations.Get(pipeline.program, [&] {
        const auto name = program_name(pipeline.program);
        const auto get = [&](const char* key) {
            return glGetUniformLocation(name, key);
        };
        return BatchLocations{get("u_materialId"),
                              get("u_skinnedAlbedoLayer"),
                              get("u_skinnedNormalLayer"),
                              get("u_alphaTest"),
                              get("u_staticNormalsBound"),
                              get("u_staticSurfaceLayer"),
                              get("u_staticDoubleSided"),
                              get("u_staticMetallicFactor"),
                              get("u_windStrength"),
                              get("u_hasWind"),
                              get("u_forceFlat"),
                              get("u_leafSurface"),
                              get("u_kitFlags"),
                              get("u_kitBaseFactor"),
                              get("u_kitEmission"),
                              get("u_kitCutoff"),
                              get("u_hasPreviousModel"),
                              get("u_leafLight"),
                              valid_surface_layout(name)};
    });
    if (!loc.valid_surface)
        return false;
    glUniform1i(loc.material, draw.material);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo);
    if (own) {
        glBindTextureUnit(5, image(page[1]));
        glBindTextureUnit(6, image(page[2]));
    }
    const auto light = texture ? texture->leafLight : glm::vec4(1, 1, 1, 0);
    glUniform4f(loc.leaf_light, light.x, light.y, light.z, light.w);
    glUniform1i(loc.albedo, texture ? texture->albedoLayer : -1);
    glUniform1i(loc.normal, texture ? texture->normalLayer : -1);
    glUniform1i(loc.alpha, draw.alpha_test);
    glUniform1i(loc.normals_bound, texture != nullptr);
    glUniform1i(loc.surface, texture ? texture->surfaceLayer : -1);
    glUniform1i(loc.two_sided, texture && texture->doubleSided && texture->flipBackNormals);
    if (texture)
        glUniform1f(loc.metallic, texture->metallicFactor);
    glUniform1f(loc.wind, draw.wind);
    glUniform1i(loc.has_wind, mesh.wind != 0);
    glUniform1i(loc.flat, draw.flat);
    glUniform1i(loc.leaf, draw.leaf_surface);
    const auto& surface = draw.compiled_material;
    const bool compiled = surface != Authoring::LMeshMaterial{};
    const bool mask = surface.alpha_mode == Authoring::LMeshAlphaMode::Mask;
    const int flags =
        (compiled ? 1 : 0) | (mask ? 2 : 0) | (mesh.base ? 4 : 0) | (mesh.emission ? 8 : 0);
    glUniform1i(loc.kit, flags);
    if (flags) {
        glUniform4fv(loc.base_factor, 1, surface.base_color.data());
        glUniform4f(loc.emission,
                    surface.emissive[0],
                    surface.emissive[1],
                    surface.emissive[2],
                    surface.emission_intensity);
        glUniform1f(loc.cutoff, surface.alpha_cutoff);
        if (mesh.base) {
            glBindTextureUnit(7, mesh.base);
            glBindSampler(7, 0);
        }
        if (mesh.emission) {
            glBindTextureUnit(8, mesh.emission);
            glBindSampler(8, 0);
        }
    }
    set_cull(draw.cull);
    const std::size_t total = draw.indirect ? draw.indirect->instances : batch.matrices.size();
    // Split the existing matrix upload in two only when both poses are needed.
    const auto capacity = StaticInstanceBatchCapacity(moving);
    glUniform1i(loc.previous_model, moving);
    for (std::size_t offset = 0; offset < total; offset += capacity) {
        const auto count = std::min(capacity, total - offset);
        glBindVertexArray(mesh.vao);
        PreserveReplayObject(ReplayObjectKind::VertexArray, mesh.vao);
        GLsizei stride = sizeof(StaticInstanceSurface);
        std::size_t base = 0;
        if (draw.indirect) {
            glBindBuffer(GL_ARRAY_BUFFER, indirect.items);
            stride = sizeof(CullInstance);
            columns(3, 4, stride);
            base = offsetof(CullInstance, surface);
        } else {
            upload(storage->matrices, batch.matrices.subspan(offset, count));
            columns(3, 4, sizeof(Mat4));
            if (moving) {
                const auto previous = draw.previous_models.subspan(offset, count);
                const auto baseOffset = capacity * sizeof(Mat4);
                glBufferSubData(GL_ARRAY_BUFFER,
                                static_cast<GLintptr>(baseOffset),
                                static_cast<GLsizeiptr>(previous.size_bytes()),
                                previous.data());
                columns(12, 4, sizeof(Mat4), baseOffset);
            }
            upload(storage->surfaces, draw.surfaces.subspan(offset, count));
        }
        const auto attribute = [&](GLuint location, GLenum type, std::size_t field) {
            glEnableVertexAttribArray(location);
            glVertexAttribPointer(location,
                                  type == GL_FLOAT ? 3 : 4,
                                  type,
                                  type == GL_FLOAT ? GL_FALSE : GL_TRUE,
                                  stride,
                                  reinterpret_cast<const void*>(base + field));
            glVertexAttribDivisor(location, 1);
        };
        attribute(7, GL_FLOAT, 0);
        attribute(9, GL_FLOAT, offsetof(StaticInstanceSurface, variation));
        constexpr auto story = offsetof(StaticInstanceSurface, story);
        attribute(10, GL_UNSIGNED_BYTE, story);
        attribute(11, GL_UNSIGNED_BYTE, story + offsetof(Props::StoryState, damage));
        if (draw.indirect) {
            Gl::submit_elements(storage->counted,
                                indirect.commands,
                                indirect.counts,
                                draw.indirect->first,
                                draw.indirect->capacity,
                                draw.indirect->bin);
        } else if (draw.split_ids) {
            for (GLuint instance = 0; instance < count; ++instance) {
                draw.identity(pipeline.program);
                AttributedGl::Submit(glDrawElementsInstancedBaseInstance,
                                     GLenum{GL_TRIANGLES},
                                     static_cast<GLsizei>(batch.indices),
                                     GLenum{GL_UNSIGNED_INT},
                                     nullptr,
                                     1,
                                     instance);
            }
        } else {
            draw_indexed(batch.indices, count);
        }
        if (moving) {
            for (GLuint location = 12; location < 16; ++location)
                glDisableVertexAttribArray(location);
        }
        glBindVertexArray(0);
    }
    if (own) {
        // The next draw expects the arrays that bind_gbuffer set.
        glBindTextureUnit(5, image(normals));
        glBindTextureUnit(6, image(surfaces));
    }
    return true;
}

// Other devices keep no state between draws.
static bool on_opengl() {
    return current_device().capabilities().backend == Backend::Gl;
}

void finish_instances(bool cull) {
    if (on_opengl())
        set_cull(cull);
}

// ShadowDraw has already selected the layer, matrix and depth policy.
bool bind_casters(ProgramHandle program,
                  BufferHandle streams,
                  float time,
                  const RenderResourceRegistry* resources,
                  TextureHandle image) {
    if (!on_opengl()) {
        // Every caster names its program and images again, and there is no unit to fill.
        if (!program || !streams || (image && !(resources && resources->valid(image))))
            return false;
        set_uniform(program, "u_time", time);
        return true;
    }
    const auto* storage = instance_streams().find(streams);
    if (!storage || !active_program(program))
        return false;
    const auto albedo =
        resources ? Resources::sampled_name(*resources, image, ViewDimension::Array2D) : 0;
    if (image && (!albedo || !model_array(albedo, true)))
        return false;
    set_uniform(program, "u_time", time);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo);
    return true;
}

bool Gl::draw_casters(const CasterDraw& draw) {
    const auto& batch = draw.batch;
    const auto* storage = instance_streams().find(batch.streams);
    const auto mesh = Resources::mesh_names(batch.geometry);
    if (!storage || !active_program(draw.program) || !valid_instances(batch, mesh) ||
        batch.matrices.size() > kStaticInstanceCapacity)
        return false;
    const auto albedo =
        draw.resources
            ? Resources::sampled_name(*draw.resources, draw.albedo, ViewDimension::Array2D)
            : 0;
    if ((draw.albedo && (!albedo || !model_array(albedo, true))) ||
        !valid_layer(albedo, draw.albedo_layer))
        return false;
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo);
    set_uniform(draw.program, "u_alphaTest", draw.alpha_test);
    set_uniform(draw.program, "u_albedoLayer", draw.albedo_layer);
    set_uniform(draw.program, "u_windStrength", draw.wind);
    set_uniform(draw.program, "u_hasWind", mesh.wind ? 1 : 0);
    set_cull(!draw.two_sided);
    glCullFace(GL_FRONT);
    glBindVertexArray(mesh.vao);
    upload(storage->matrices, batch.matrices);
    columns(3, 4, sizeof(Mat4));
    draw_indexed(batch.indices, batch.matrices.size());
    return true;
}
void finish_casters() {
    if (!on_opengl())
        return;
    glBindVertexArray(0);
    glEnable(GL_CULL_FACE);
}

bool Gl::draw_skinned_caster(const SkinnedCasterDraw& draw) {
    const auto* storage = palettes().find(draw.palette);
    const auto mesh = Resources::mesh_names(draw.geometry);
    // The caster was admitted with a palette that fits. Never grow storage here.
    if (!storage || !draw.joints || draw.matrices.size() != std::size_t{draw.joints} * 16 ||
        !active_program(draw.program) || !valid_skin(mesh, draw.indices) ||
        !valid_ranges(draw.ranges, draw.indices) ||
        static_cast<GLint64>(draw.matrices.size_bytes()) > buffer_size(storage->name))
        return false;
    set_uniform(draw.program, "u_lightSpaceMatrix", draw.light_space);
    set_uniform(draw.program, "u_model", draw.model);
    set_uniform(draw.program, "u_alphaTest", 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage->name);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                    0,
                    static_cast<GLsizeiptr>(draw.matrices.size_bytes()),
                    draw.matrices.data());
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, storage->name);
    glBindVertexArray(mesh.vao);
    submit_ranges(draw.ranges, draw.indices);
    glBindVertexArray(0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return true;
}

bool Gl::draw_impostors(const ImpostorDraw& draw) {
    const auto* storage = instance_streams().find(draw.streams);
    if (!storage || draw.instances.empty() || draw.grid <= 0 || !bound_target(draw.stage) ||
        !valid_layout(draw.program, draw.diagnostic, "gbuffer_impostor"))
        return false;
    const auto atlas = [&](TextureHandle handle) {
        return Resources::sampled_name(draw.stage.resources, handle, ViewDimension::Image2D);
    };
    const auto albedo = atlas(draw.images.albedo);
    const auto normal = atlas(draw.images.normal);
    if (!albedo || !normal || albedo == normal)
        return false;
    const auto side = atlas_side(albedo);
    if (!side || !ValidTreeAtlasGrid(static_cast<u32>(side), draw.grid) ||
        side != atlas_side(normal) || feedback(draw.stage.resources, albedo) ||
        feedback(draw.stage.resources, normal))
        return false;
    bind_program(draw.program);
    draw.parameters(draw.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, albedo);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, normal);
    for (std::size_t offset = 0; offset < draw.instances.size();
         offset += kStaticInstanceCapacity) {
        const auto count = std::min(kStaticInstanceCapacity, draw.instances.size() - offset);
        upload(storage->quads, draw.instances.subspan(offset, count));
        glBindVertexArray(storage->vao);
        glDisable(GL_CULL_FACE);
        AttributedGl::Submit(
            glDrawArraysInstanced, GLenum{GL_TRIANGLE_STRIP}, 0, 4, static_cast<GLsizei>(count));
        glBindVertexArray(0);
    }
    return true;
}

void GBufferCaller::save(const GBuffer& target, bool cull) {
    if (without_opengl())
        return;
    original_ = Resources::name(target.owner, target.target);
    cull_ = cull;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao_);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_);
}

void GBufferCaller::restore(const GBuffer& target) const noexcept {
    if (without_opengl())
        return;
    const auto current = [&](int saved) {
        const auto name = static_cast<GLuint>(saved);
        return original_ && name == original_ ? Resources::name(target.owner, target.target) : name;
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
            .draw_framebuffer = Resources::name(target.owner, target.target)};
}

void finish_terrain() {
    if (without_opengl())
        return;
    glBindVertexArray(0);
}
void finish_gbuffer() {
    if (without_opengl())
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
} // namespace Rhi

void ImpostorAtlasTextures::discard() {
    if (albedoTex || normalTex)
        DeleteImpostorTextures(std::exchange(albedoTex, 0), std::exchange(normalTex, 0));
    for (auto* image : {&albedoImage, &normalImage}) {
        const auto old = std::exchange(*image, {});
        if (auto* device = Rhi::PassResources::owner(old))
            device->release(old);
    }
}

void Rhi::ImpostorImages::retire(RenderResourceRegistry& resources) {
    if (albedo)
        (void)resources.release(std::exchange(albedo, {}));
    if (normal)
        (void)resources.release(std::exchange(normal, {}));
}

Rhi::ImpostorImages
ImpostorAtlasTextures::adopt(RenderResourceRegistry& resources, u32 side, const std::string& part) {
    using Rhi::Gl::Resources;
    Rhi::ImpostorImages images;
    const auto suffix = part.empty() ? std::string{} : "_" + part;
    try {
        if (albedoImage || normalImage) {
            if (!drawable() || !side || !ValidTreeAtlasGrid(side, grid) ||
                albedoImage == normalImage || imageSide != side)
                throw std::invalid_argument("Invalid baked impostor atlas");
            images.albedo = resources.adopt_square(
                "tree_impostor_albedo" + suffix, albedoImage, side, imagePacked);
            images.normal = resources.adopt_square(
                "tree_impostor_normal" + suffix, normalImage, side, imagePacked);
            return images;
        }
        if (!drawable() || !side || !ValidTreeAtlasGrid(side, grid) || albedoTex == normalTex ||
            static_cast<u32>(Rhi::atlas_side(albedoTex)) != side ||
            static_cast<u32>(Rhi::atlas_side(normalTex)) != side)
            throw std::invalid_argument("Invalid baked impostor atlas");
        images.albedo = Resources::adopt_atlas_image(
            resources, ("tree_impostor_albedo" + suffix).c_str(), albedoTex, side);
        images.normal = Resources::adopt_atlas_image(
            resources, ("tree_impostor_normal" + suffix).c_str(), normalTex, side);
        return images;
    } catch (...) {
        // The second insertion may fail. Release only this attempt's generations.
        images.retire(resources);
        discard();
        throw;
    }
}
} // namespace Luminumbra::Rendering
