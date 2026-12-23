#include "../DrawResources.h"
#include "../../FrameBufferObject.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "../../passes/SsaoData.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi {
DrawInputs draw_inputs(const RenderContext& ctx, RenderResourceRegistry& registry) {
    using Gl::Resources;
    DrawInputs inputs{};
    // Never replace a captured handle on rejection. Some direct hosts build
    // only legacy fields and don't share the pipeline's registry.
    auto texture = [&](std::string_view key,
                       Rendering::TextureHandle image,
                       ViewDimension dimension = ViewDimension::Image2D) -> TextureHandle {
        if (!image)
            return {};
        const auto owned = registry.texture(key);
        if (owned && Resources::sampled_name(registry, owned, dimension) == image.id)
            return owned;
        return Resources::import_texture(registry, key, image.id, dimension);
    };
    if (ctx.fullscreen.quad || ctx.fullscreen.scene.target) {
        inputs.shared = ctx.fullscreen;
    } else {
        auto& shared = inputs.shared;
        // Forward geometry hosts have no fullscreen VAO. Importing zero would
        // retire the quad already captured by later stages in this frame.
        if (ctx.screen_quad_vao)
            shared = Resources::fullscreen_inputs(registry, ctx.screen_quad_vao);
        else
            shared.scene = registry.lit_scene();
        shared.sampled_depth = texture("gbuffer_depth", ctx.gbuffer_depth);
        if (ctx.lit_scene.id && ctx.lit_scene.id != Resources::name(registry, shared.scene.target))
            shared.scene.target =
                Resources::import_target(registry, "external_scene", ctx.lit_scene.id);
        if (ctx.lit_scene_color)
            shared.scene.color = texture("lighting_color", ctx.lit_scene_color);
        if (ctx.opaque_scene)
            shared.scene.opaque = texture("lighting_opaque_color", ctx.opaque_scene);
    }
    inputs.position = texture("gbuffer_position", ctx.gbuffer_position);
    inputs.normal = texture("gbuffer_normal", ctx.gbuffer_normal);
    inputs.albedo = texture("gbuffer_albedo", ctx.gbuffer_albedo);
    inputs.material = texture("gbuffer_material", ctx.gbuffer_material);
    inputs.motion = texture("gbuffer_motion", ctx.motion_vectors);
    inputs.authored = texture("gbuffer_authored", ctx.authored_surface);
    inputs.shadows = texture("shadow_depth_array", ctx.shadow_depth_array, ViewDimension::Array2D);
    inputs.tint = texture("shadow_tint_cascades", ctx.shadow_tint_array, ViewDimension::Array2D);
    inputs.occlusion = texture("ssao_blur", ctx.ssao_blur);
    inputs.terrain = texture("terrain_textures", ctx.terrain_textures, ViewDimension::Array2D);
    inputs.material_lut = texture("material_lut", ctx.material_lut);
    inputs.field = texture("aether_field", ctx.aether_field);
    inputs.sky = ctx.sky_view ? ctx.sky_view : texture("sky_view_lut", ctx.sky_view_lut);
    inputs.transmittance =
        ctx.transmittance ? ctx.transmittance : texture("transmittance_lut", ctx.transmittance_lut);
    if (ctx.gbuffer_fbo.id) {
        inputs.depth_source = registry.fbo("gbuffer_fbo");
        if (Resources::name(registry, inputs.depth_source) != ctx.gbuffer_fbo.id)
            inputs.depth_source =
                Resources::import_target(registry, "external_depth", ctx.gbuffer_fbo.id);
    }
    return inputs;
}

void publish_scene(const RenderResourceRegistry& registry, FrameBufferObject& scene) {
    const auto handles = registry.lit_scene();
    scene.fbo_id = Gl::Resources::name(registry, handles.target);
    scene.color_texture = Gl::Resources::name(registry, handles.color);
    scene.opaque_color_texture = Gl::Resources::name(registry, handles.opaque);
    scene.depth_texture = Gl::Resources::name(registry, handles.depth);
}

void publish_occlusion(const RenderResourceRegistry& registry, SSAOData& ao) {
    ao.fbo = Gl::Resources::target_name(registry, "ssao_fbo");
    ao.blurFBO = Gl::Resources::target_name(registry, "ssao_blur_fbo");
    ao.halfFBO = Gl::Resources::target_name(registry, "ssao_half_fbo");
    ao.ssaoColorBuffer = Gl::Resources::texture_name(registry, "ssao_raw");
    ao.ssaoColorBufferBlur = Gl::Resources::texture_name(registry, "ssao_blur");
    ao.halfTex = Gl::Resources::texture_name(registry, "ssao_half");
    ao.noiseTexture = Gl::Resources::texture_name(registry, "ssao_noise");
}

void publish_texture(const RenderResourceRegistry& registry,
                     TextureHandle image,
                     u32& destination) {
    destination = Gl::Resources::name(registry, image);
}

PositionMesh create_dome(RenderResourceRegistry& registry, std::span<const float, 108> positions) {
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
    if (geometry && registry.release(mesh.geometry))
        glDeleteVertexArrays(1, &geometry);
    Gl::release_buffer(mesh.vertices);
    mesh = {};
}

TargetHandle presentation_target(RenderResourceRegistry& registry, u32 framebuffer) {
    // Retire the last import even if the new offscreen request is invalid.
    const auto live = framebuffer && glIsFramebuffer(framebuffer) ? framebuffer : 0u;
    return Gl::Resources::import_target(registry, "presentation", live);
}

TargetHandle create_dynamic_target(RenderResourceRegistry& registry, const char* label) {
    GLuint target = 0;
    glCreateFramebuffers(1, &target);
    Gl::label_gl_object(GL_FRAMEBUFFER, target, label);
    return Gl::Resources::import_target(registry, label, target);
}
void destroy_dynamic_target(RenderResourceRegistry& registry, TargetHandle& handle) {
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
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return registry.create_texture(key, desc);
}

void attach_forward(std::optional<GBufferDiagnosticAttachment>& diagnostic_attachment,
                    const RenderResourceRegistry& registry,
                    TargetHandle handle,
                    Extent extent) {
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
    return glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
}
bool culling_enabled() {
    return glIsEnabled(GL_CULL_FACE) == GL_TRUE;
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
            d.internal_format = GL_R8;
            d.format = GL_RED;
            break;
        case ColorFormat::R16:
            d.internal_format = GL_R16F;
            d.format = GL_RED;
            break;
        case ColorFormat::RG16:
            d.internal_format = GL_RG16F;
            d.format = GL_RG;
            break;
        case ColorFormat::RGB16:
            d.internal_format = GL_RGB16F;
            d.format = GL_RGB;
            break;
        case ColorFormat::RGBA16:
            d.internal_format = GL_RGBA16F;
            d.format = GL_RGBA;
            break;
    }
    d.type = format == ColorFormat::RG16 ? GL_HALF_FLOAT : GL_FLOAT;
    if (format == ColorFormat::R8Unorm)
        d.type = GL_UNSIGNED_BYTE;
    d.min_filter = d.mag_filter =
        (sampling == Sampling::LinearClamp || sampling == Sampling::Linear) ? GL_LINEAR
                                                                            : GL_NEAREST;
    if (sampling == Sampling::LinearClamp) {
        d.wrap_s = d.wrap_t = GL_CLAMP_TO_EDGE;
        if (depth)
            d.wrap_r = GL_CLAMP_TO_EDGE;
    }
    if (sampling == Sampling::NearestRepeat)
        d.wrap_s = d.wrap_t = GL_REPEAT;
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
        return desc && desc->internal_format == GL_R8 && desc->width == extent.width &&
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
        if (desc->internal_format != GL_R8)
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
    for (auto handle : std::to_array({masks.reactive, masks.composition}))
        glClearTexImage(Gl::Resources::name(registry, handle), 0, GL_RED, GL_UNSIGNED_BYTE, &zero);
    return masks;
}

TargetHandle create_color_target(RenderResourceRegistry& registry,
                                 const char* key,
                                 const char* color,
                                 const char* label,
                                 const char* depth) {
    FboDesc desc;
    desc.attachments = {{GL_COLOR_ATTACHMENT0, color}};
    if (depth)
        desc.attachments.push_back({GL_DEPTH_ATTACHMENT, depth});
    desc.debug_label = label;
    return registry.create_fbo(key, desc);
}

DepthHandle
create_depth(RenderResourceRegistry& registry, const char* key, Extent extent, const char* label) {
    RenderbufferDesc desc;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.internal_format = GL_DEPTH_COMPONENT32F;
    desc.debug_label = label;
    return registry.create_renderbuffer(key, desc);
}

TextureHandle create_attachment(RenderResourceRegistry& registry, Extent extent) {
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
    Gl::label_gl_object(GL_TEXTURE, texture, "lighting_pass.contribution_texture");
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
    if (!desc || desc->internal_format != GL_RG16F || desc->type != GL_HALF_FLOAT ||
        desc->layers != 1 || desc->depth ||
        registry.texture_allocation_bytes(*desc) != data.size_bytes() || data.empty())
        return false;
    glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(registry, handle));
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    static_cast<GLsizei>(desc->width),
                    static_cast<GLsizei>(desc->height),
                    desc->format,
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
    if (!desc || desc->type != GL_FLOAT || desc->layers != 1 ||
        (desc->internal_format != GL_RGB16F && desc->internal_format != GL_RGBA16F) ||
        registry.texture_allocation_bytes(*desc) != data.size_bytes() / 2 || data.empty())
        return false;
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
                            desc->format,
                            GL_FLOAT,
                            data.data());
        return glGetError() == GL_NO_ERROR;
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, desc->format, GL_FLOAT, data.data());
    if (desc->format != GL_RGB)
        glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}
} // namespace Luminumbra::Rendering::Rhi
