#include "../DrawResources.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "../PassResources.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <glad/glad.h>
#include <glm/gtc/packing.hpp>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
DrawInputs draw_inputs(const RenderContext& ctx, RenderResourceRegistry& registry) {
    if (ctx.registry != &registry)
        return {};
    return {ctx.fullscreen,
            ctx.gbuffer_position,
            ctx.gbuffer_normal,
            ctx.gbuffer_albedo,
            ctx.gbuffer_material,
            ctx.motion_vectors,
            ctx.authored_surface,
            ctx.shadow_depth_array,
            ctx.shadow_tint_array,
            ctx.ssao_blur,
            ctx.terrain_textures,
            ctx.material_lut,
            ctx.aether_field,
            ctx.sky_view,
            ctx.transmittance,
            ctx.gbuffer_fbo};
}

OcclusionTargets occlusion_targets(const RenderResourceRegistry& registry) {
    return {registry.fbo("ssao_fbo"),
            registry.fbo("ssao_blur_fbo"),
            registry.fbo("ssao_half_fbo"),
            registry.texture("ssao_raw"),
            registry.texture("ssao_blur"),
            registry.texture("ssao_half")};
}

PositionMesh create_dome(RenderResourceRegistry& registry, std::span<const float, 108> positions) {
    if (auto* other = PassResources::current())
        return {registry.create_mesh(*other, MeshShape::Triangles, positions), {}};
    GLuint geometry = 0, vertices = 0;
    glGenVertexArrays(1, &geometry);
    glGenBuffers(1, &vertices);
    glBindVertexArray(geometry);
    Gl::label_gl_object(GL_VERTEX_ARRAY, geometry, "skybox.vao");
    glBindBuffer(GL_ARRAY_BUFFER, vertices);
    Gl::label_gl_object(GL_BUFFER, vertices, "skybox.vbo");
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(positions.size_bytes()),
                 positions.data(),
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    glBindVertexArray(0);
    return {Gl::Resources::import_geometry(registry, "skybox", geometry),
            Gl::frame_buffers().insert_buffer(vertices, positions.size_bytes())};
}

void destroy_dome(RenderResourceRegistry& registry, PositionMesh& mesh) {
    const auto geometry = Gl::Resources::name(registry, mesh.geometry);
    if (registry.release(mesh.geometry) && geometry)
        glDeleteVertexArrays(1, &geometry);
    Gl::release_buffer(mesh.vertices);
    mesh = {};
}

TargetHandle create_dynamic_target(RenderResourceRegistry& registry, const char* label) {
    if (auto* other = PassResources::current())
        return other->create_open_target();
    GLuint target = 0;
    glCreateFramebuffers(1, &target);
    Gl::label_gl_object(GL_FRAMEBUFFER, target, label);
    return Gl::Resources::import_target(registry, label, target);
}
void destroy_dynamic_target(RenderResourceRegistry& registry, TargetHandle& handle) {
    if (auto* other = PassResources::owner(handle))
        other->release(handle);
    const auto target = Gl::Resources::name(registry, handle);
    if (target && registry.release(handle))
        glDeleteFramebuffers(1, &target);
    handle = {};
}
void detach_color(const RenderResourceRegistry& registry, TargetHandle handle) {
    const auto target = Gl::Resources::name(registry, handle);
    if (target && glIsFramebuffer(target))
        glNamedFramebufferTexture(target, GL_COLOR_ATTACHMENT0, 0, 0);
}
TextureHandle
create_scratch(RenderResourceRegistry& registry, const char* key, const TextureDesc& desc) {
    // Null data allocates storage, even when the replay host has a bound unpack buffer.
    if (!PassResources::current())
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return registry.create_texture(key, desc);
}

void attach_forward(std::optional<GBufferDiagnosticAttachment>& diagnostic_attachment,
                    const RenderResourceRegistry& registry,
                    TargetHandle handle,
                    Extent extent) {
    if (without_opengl()) {
        diagnostic_attachment.emplace(handle, DiagnosticExtent{extent.width, extent.height});
        return;
    }
    const auto framebuffer = Gl::Resources::name(registry, handle);
    if (!framebuffer || !glIsFramebuffer(framebuffer)) {
        // A stale target must refuse the active capture just like a missing
        // color attachment. Silently skipping it could certify deferred IDs.
        diagnostic_attachment.emplace(0u, 0u, DiagnosticExtent{extent.width, extent.height});
        return;
    }
    GLint color_texture = 0;
    GLint attachment_type = 0;
    glGetNamedFramebufferAttachmentParameteriv(
        framebuffer, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &attachment_type);
    if (attachment_type == GL_TEXTURE) {
        glGetNamedFramebufferAttachmentParameteriv(framebuffer,
                                                   GL_COLOR_ATTACHMENT0,
                                                   GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                   &color_texture);
    }
    diagnostic_attachment.emplace(framebuffer,
                                  static_cast<GLuint>(color_texture),
                                  DiagnosticExtent{extent.width, extent.height});
}

bool depth_test_enabled() {
    return without_opengl() || glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
}
bool culling_enabled() {
    return without_opengl() || glIsEnabled(GL_CULL_FACE) == GL_TRUE;
}

TextureHandle create_color(RenderResourceRegistry& registry,
                           const char* key,
                           Extent extent,
                           ColorFormat format,
                           Sampling sampling,
                           const char* label,
                           ColorUse use,
                           u32 depth) {
    TextureDesc d;
    d.width = extent.width;
    d.height = extent.height;
    d.depth = depth;
    switch (format) {
        case ColorFormat::R8Unorm:
            d.format = StorageFormat::R8Unorm;
            break;
        case ColorFormat::R16:
            d.format = StorageFormat::R16F;
            break;
        case ColorFormat::R32:
            d.format = StorageFormat::R32F;
            break;
        case ColorFormat::RG16:
            d.format = StorageFormat::RG16F;
            break;
        case ColorFormat::RGB16:
            d.format = StorageFormat::RGB16F;
            break;
        case ColorFormat::RGBA16:
            d.format = StorageFormat::RGBA16F;
            break;
    }
    d.min_filter = d.mag_filter =
        (sampling == Sampling::LinearClamp || sampling == Sampling::Linear)
            ? SamplerFilter::Linear
            : SamplerFilter::Nearest;
    if (sampling == Sampling::LinearClamp) {
        d.wrap_s = d.wrap_t = SamplerWrap::ClampToEdge;
        if (depth)
            d.wrap_r = SamplerWrap::ClampToEdge;
    }
    if (sampling == Sampling::NearestRepeat)
        d.wrap_s = d.wrap_t = SamplerWrap::Repeat;
    if (use == ColorUse::History)
        d.lifetime = ResourceLifetime::History;
    if (use == ColorUse::Sampled)
        d.expected_layout = "sampled";
    d.debug_label = label;
    return registry.create_texture(key, d);
}

bool Gl::MaskOutputs::valid(const RenderResourceRegistry& registry,
                            TransparencyMasks masks,
                            Extent extent) {
    if (!masks.reactive && !masks.composition && !masks.disocclusion)
        return true;
    const auto matches = [&](const char* key, TextureHandle handle) {
        const auto* desc = registry.owned_texture_desc(key);
        return desc && desc->format == StorageFormat::R8Unorm && desc->width == extent.width &&
               desc->height == extent.height && registry.texture(key) == handle;
    };
    return masks && matches("reactive", masks.reactive) &&
           matches("transparency_composition", masks.composition) &&
           matches("disocclusion", masks.disocclusion);
}

Gl::MaskOutputs::MaskOutputs(const RenderResourceRegistry& registry, TransparencyMasks masks)
    : active_(static_cast<bool>(masks)) {
    if (!active_)
        return;
    for (GLuint i = 0; i < buffers_.size(); ++i) {
        GLint buffer = 0;
        glGetIntegerv(GL_DRAW_BUFFER0 + i, &buffer);
        buffers_[i] = static_cast<GLenum>(buffer);
    }
    auto outputs = buffers_;
    GLuint slot = 1;
    for (const auto image : std::to_array({masks.reactive, masks.composition})) {
        auto& state = blend_[slot - 1];
        state.enabled = glIsEnabledi(GL_BLEND, slot) == GL_TRUE;
        glGetIntegeri_v(GL_BLEND_SRC_RGB, slot, &state.src);
        glGetIntegeri_v(GL_BLEND_DST_RGB, slot, &state.dst);
        glGetIntegeri_v(GL_BLEND_SRC_ALPHA, slot, &state.src_alpha);
        glGetIntegeri_v(GL_BLEND_DST_ALPHA, slot, &state.dst_alpha);
        outputs[slot] = GL_COLOR_ATTACHMENT0 + slot;
        glFramebufferTexture2D(
            GL_DRAW_FRAMEBUFFER, outputs[slot], GL_TEXTURE_2D, Resources::name(registry, image), 0);
        glEnablei(GL_BLEND, slot);
        // Union of successive coverages. A full rejection stays latched.
        glBlendFunci(slot, GL_ONE, GL_ONE_MINUS_SRC_COLOR);
        ++slot;
    }
    glDrawBuffers(static_cast<GLsizei>(outputs.size()), outputs.data());
}

Gl::MaskOutputs::~MaskOutputs() {
    if (!active_)
        return;
    glDrawBuffers(static_cast<GLsizei>(buffers_.size()), buffers_.data());
    GLuint slot = 1;
    for (const auto& state : blend_) {
        glFramebufferTexture2D(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + slot, GL_TEXTURE_2D, 0, 0);
        glBlendFuncSeparatei(slot,
                             static_cast<GLenum>(state.src),
                             static_cast<GLenum>(state.dst),
                             static_cast<GLenum>(state.src_alpha),
                             static_cast<GLenum>(state.dst_alpha));
        if (!state.enabled)
            glDisablei(GL_BLEND, slot);
        ++slot;
    }
}

TransparencyMasks
prepare_transparency_masks(RenderResourceRegistry& registry, Extent extent, bool frozen) {
    const auto prepare = [&](const char* key) -> TextureHandle {
        const auto* desc = registry.owned_texture_desc(key);
        if (!desc) {
            if (frozen)
                return {};
            return create_color(
                registry, key, extent, ColorFormat::R8Unorm, Sampling::Nearest, key);
        }
        if (desc->format != StorageFormat::R8Unorm)
            return {};
        if ((desc->width != extent.width || desc->height != extent.height) &&
            (frozen || !registry.resize_texture(key, extent.width, extent.height)))
            return {};
        return registry.texture(key);
    };
    TransparencyMasks masks{
        prepare("reactive"), prepare("transparency_composition"), prepare("disocclusion")};
    if (!masks)
        return {};
    // Clear even on frames where the scheduler prunes both OIT stages.
    constexpr GLubyte zero = 0;
    for (auto handle : std::to_array({masks.reactive, masks.composition})) {
        if (auto* other = PassResources::owner(handle)) {
            if (!other->clear(handle, 0))
                return {};
            continue;
        }
        glClearTexImage(Gl::Resources::name(registry, handle), 0, GL_RED, GL_UNSIGNED_BYTE, &zero);
    }
    return masks;
}

TargetHandle create_color_target(RenderResourceRegistry& registry,
                                 const char* key,
                                 const char* color,
                                 const char* label,
                                 const char* depth) {
    FboDesc desc;
    desc.attachments = {{AttachmentAspect::Color0, color}};
    if (depth)
        desc.attachments.push_back({AttachmentAspect::Depth, depth, ResourceKind::DepthAttachment});
    desc.debug_label = label;
    return registry.create_fbo(key, desc);
}

DepthHandle
create_depth(RenderResourceRegistry& registry, const char* key, Extent extent, const char* label) {
    RenderbufferDesc desc;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.format = StorageFormat::Depth32F;
    desc.debug_label = label;
    return registry.create_renderbuffer(key, desc);
}

TextureHandle create_attachment(RenderResourceRegistry& registry, Extent extent) {
    constexpr const char* label = "lighting_pass.contribution_texture";
    if (auto* other = PassResources::current())
        return other->create_texture({.width = extent.width,
                                      .height = extent.height,
                                      .format = StorageFormat::RGBA16F,
                                      .min_filter = SamplerFilter::Nearest,
                                      .mag_filter = SamplerFilter::Nearest,
                                      .wrap_s = SamplerWrap::ClampToEdge,
                                      .wrap_t = SamplerWrap::ClampToEdge},
                                     label);
    GLuint texture = 0;
    GLint maximum = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum);
    if (maximum <= 0 || extent.width > static_cast<unsigned int>(maximum) ||
        extent.height > static_cast<unsigned int>(maximum)) {
        return {};
    }
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glGenTextures(1, &texture);
    if (texture == 0) {
        return {};
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    Gl::label_gl_object(GL_TEXTURE, texture, label);
    glTexStorage2D(GL_TEXTURE_2D,
                   1,
                   GL_RGBA16F,
                   static_cast<GLsizei>(extent.width),
                   static_cast<GLsizei>(extent.height));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GLint allocated = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &allocated);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
    if (allocated != static_cast<GLint>(extent.width)) {
        glDeleteTextures(1, &texture);
        return {};
    }

    return Gl::Resources::import_texture(registry, "lighting.contributions", texture);
}
void destroy_attachment(RenderResourceRegistry& registry, TextureHandle& handle) {
    if (auto* other = PassResources::owner(handle))
        other->release(handle);
    const auto texture = Gl::Resources::name(registry, handle);
    if (texture && registry.release(handle))
        glDeleteTextures(1, &texture);
    handle = {};
}
bool upload_half_color(const RenderResourceRegistry& registry,
                       std::string_view key,
                       TextureHandle handle,
                       std::span<const std::uint16_t> data) {
    const auto* desc =
        handle && registry.texture(key) == handle ? registry.owned_texture_desc(key) : nullptr;
    if (!desc || desc->format != StorageFormat::RG16F || desc->layers != 1 || desc->depth ||
        registry.texture_allocation_bytes(*desc) != data.size_bytes() || data.empty())
        return false;
    if (auto* other = PassResources::owner(handle)) {
        std::vector<float> texels(data.size());
        std::ranges::transform(data, texels.begin(), glm::unpackHalf1x16);
        return other->write(handle, texels);
    }
    glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(registry, handle));
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    static_cast<GLsizei>(desc->width),
                    static_cast<GLsizei>(desc->height),
                    Gl::native_format(desc->format).pixels,
                    GL_HALF_FLOAT,
                    data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}
bool upload_color(const RenderResourceRegistry& registry,
                  std::string_view key,
                  TextureHandle handle,
                  std::span<const float> data) {
    const auto* desc =
        handle && registry.texture(key) == handle ? registry.owned_texture_desc(key) : nullptr;
    if (!desc || desc->layers != 1 ||
        (desc->format != StorageFormat::RGB16F && desc->format != StorageFormat::RGBA16F) ||
        registry.texture_allocation_bytes(*desc) != data.size_bytes() / 2 || data.empty())
        return false;
    if (auto* other = PassResources::owner(handle))
        return other->write(handle, data);
    const auto texture = Gl::Resources::name(registry, handle);
    const auto width = static_cast<GLsizei>(desc->width);
    const auto height = static_cast<GLsizei>(desc->height);
    if (desc->depth) {
        glTextureSubImage3D(texture,
                            0,
                            0,
                            0,
                            0,
                            width,
                            height,
                            static_cast<GLsizei>(desc->depth),
                            Gl::native_format(desc->format).pixels,
                            GL_FLOAT,
                            data.data());
        return glGetError() == GL_NO_ERROR;
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    width,
                    height,
                    Gl::native_format(desc->format).pixels,
                    GL_FLOAT,
                    data.data());
    if (desc->format != StorageFormat::RGB16F)
        glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}
} // namespace Luminumbra::Rendering::Rhi
