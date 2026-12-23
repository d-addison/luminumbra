#include "../GlassDraw.h"
#include "../../AttributedGl.h"
#include "../../DiagnosticDrawTable.h"
#include "../../FarWorldReplay.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "../../RenderInputs.h"
#include "../../Shader.h"
#include "../DrawResources.h"
#include "../Program.h"
#include "GlassRevealTarget.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "core/Log.h"

#include <algorithm>
#include <cmath>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <initializer_list>
#include <limits>
#include <optional>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
struct GlassStorage {
    GlassStorage() = default;
    GlassStorage(const GlassStorage&) = delete;
    GlassStorage& operator=(const GlassStorage&) = delete;

    GLuint m_fbo = 0;
    GLuint m_accum_tex = 0;
    GLuint m_reveal_tex = 0;
    bool m_reveal_borrowed = false;
    DepthHandle depth;
    TextureHandle donor_handle;
    Extent extent{};

    ~GlassStorage() {
        if (m_fbo)
            glDeleteFramebuffers(1, &m_fbo);
        if (m_accum_tex)
            glDeleteTextures(1, &m_accum_tex);
        if (m_reveal_tex && !m_reveal_borrowed)
            glDeleteTextures(1, &m_reveal_tex);
    }

    bool ready() const {
        return m_fbo != 0 && m_accum_tex != 0 && m_reveal_tex != 0;
    }
    bool create_targets(GLuint shared_depth, GLuint offered);
};

namespace {
using Gl::Resources;

auto& glass_targets() {
    static thread_local ResourcePool<ResourceKind::Target, GlassStorage> pool;
    return pool;
}

bool valid_depth(GLuint depth, Extent extent) {
    if (!depth || !glIsRenderbuffer(depth))
        return false;
    auto property = [depth](GLenum key) {
        GLint value = 0;
        glGetNamedRenderbufferParameteriv(depth, key, &value);
        return value;
    };
    const auto format = property(GL_RENDERBUFFER_INTERNAL_FORMAT);
    return (format == GL_DEPTH_COMPONENT32F || format == GL_DEPTH_COMPONENT24) &&
           property(GL_RENDERBUFFER_WIDTH) == static_cast<GLint>(extent.width) &&
           property(GL_RENDERBUFFER_HEIGHT) == static_cast<GLint>(extent.height) &&
           property(GL_RENDERBUFFER_SAMPLES) == 0;
}

const GlassStorage*
resolve_targets(const RenderResourceRegistry& resources, TargetHandle handle, Extent extent) {
    const auto* storage = glass_targets().find(handle);
    if (!storage || storage->extent.width != extent.width ||
        storage->extent.height != extent.height || !resources.valid(storage->depth) ||
        (storage->m_reveal_borrowed &&
         Resources::sampled_name(resources, storage->donor_handle, ViewDimension::Image2D) !=
             storage->m_reveal_tex))
        return nullptr;
    return storage;
}

// Direct hosts may use constant attributes. For enabled streams check the last
// fetch, including separate attribute and binding offsets, before any binds.
bool valid_stream(GLuint vao, GLuint index, GLint components, GLint vertices) {
    auto property = [vao](GLuint slot, GLenum key) {
        GLint value = 0;
        glGetVertexArrayIndexediv(vao, slot, key, &value);
        return value;
    };
    if (!property(index, GL_VERTEX_ATTRIB_ARRAY_ENABLED))
        return true;
    const auto binding = static_cast<GLuint>(property(index, GL_VERTEX_ATTRIB_BINDING));
    const auto buffer = static_cast<GLuint>(property(binding, GL_VERTEX_BINDING_BUFFER));
    const GLint stride = property(binding, GL_VERTEX_BINDING_STRIDE);
    const GLint relative = property(index, GL_VERTEX_ATTRIB_RELATIVE_OFFSET);
    if (!buffer || property(index, GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_FLOAT ||
        property(index, GL_VERTEX_ATTRIB_ARRAY_SIZE) != components ||
        property(binding, GL_VERTEX_BINDING_DIVISOR) != 0 || stride < components * 4 ||
        relative < 0)
        return false;
    GLint64 offset = 0, bytes = 0;
    glGetVertexArrayIndexed64iv(vao, binding, GL_VERTEX_BINDING_OFFSET, &offset);
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &bytes);
    return offset >= 0 && bytes >= offset &&
           bytes - offset >=
               relative + static_cast<GLint64>(vertices - 1) * stride + components * 4;
}

bool valid_image(GLuint image, Extent extent, bool sampled_depth = false) {
    if (!image || !glIsTexture(image))
        return false;
    GLint target = 0, width = 0, height = 0, type = 0;
    glGetTextureParameteriv(image, GL_TEXTURE_TARGET, &target);
    if (target != GL_TEXTURE_2D)
        return false;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_RED_TYPE, &type);
    if (sampled_depth && type == GL_NONE)
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_DEPTH_TYPE, &type);
    return width == static_cast<GLint>(extent.width) &&
           height == static_cast<GLint>(extent.height) &&
           (type == GL_FLOAT || type == GL_UNSIGNED_NORMALIZED || type == GL_SIGNED_NORMALIZED);
}

bool valid_destination(GLuint fbo, const GlassStorage& storage) {
    if (!fbo || !glIsFramebuffer(fbo) || fbo == storage.m_fbo ||
        glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    auto property = [fbo](GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(fbo, GL_COLOR_ATTACHMENT0, key, &value);
        return value;
    };
    if (property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) != GL_TEXTURE ||
        property(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL) != 0)
        return false;
    const auto color = static_cast<GLuint>(property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME));
    return color != storage.m_accum_tex && color != storage.m_reveal_tex &&
           valid_image(color, storage.extent);
}

bool valid_program(ProgramHandle program,
                   std::string_view pass,
                   std::initializer_list<std::string_view> samplers) {
    const auto* layout = declared_layout(program);
    if (!layout || layout->pass_name != pass || layout->samplers.size() != samplers.size())
        return false;
    std::size_t unit = 0;
    for (const auto name : samplers) {
        const auto& input = layout->samplers[unit];
        if (input.name != name || input.type != SamplerType::Sampler2D ||
            (input.unit >= 0 && input.unit != static_cast<int>(unit)))
            return false;
        ++unit;
    }
    return true;
}

enum PaneUniform : std::size_t {
    kPaneModel,
    kPaneTint,
    kPaneThickness,
    kPaneOpacity
};
constexpr auto kPaneUniformNames =
    std::to_array<const char*>({"u_model", "u_tint", "u_thickness", "u_opacity"});

const auto& pane_locations(GlassPaneBindings& cache, ProgramHandle program) {
    if (cache.program != program) {
        const auto name = Gl::program_name(program);
        for (std::size_t i = 0; i < kPaneUniformNames.size(); ++i)
            cache.locations[i] = glGetUniformLocation(name, kPaneUniformNames[i]);
        cache.program = program;
    }
    return cache.locations;
}

bool valid_runtime_glass(const RuntimeGlassBatch& batch) {
    return !batch.models.empty() && batch.material.valid() &&
           batch.material.alpha_mode == Authoring::LMeshAlphaMode::Blend &&
           (batch.optics.transmission == 0 || batch.optics.valid()) &&
           Gl::valid_static_mesh(Resources::mesh_names(batch.geometry), batch.indices);
}

void draw_runtime_glass(std::span<const RuntimeGlassBatch> batches, ProgramHandle program) {
    GLint front = 0, cull = 0;
    glGetIntegerv(GL_FRONT_FACE, &front);
    glGetIntegerv(GL_CULL_FACE_MODE, &cull);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    set_uniform(program, "u_mesh", true);
    set_uniform(program, "u_runtimeMesh", true);
    set_uniform(program, "u_baseColor", 1);
    set_uniform(program, "u_emissive", 2);
    for (const auto& batch : batches) {
        const auto& material = batch.material;
        const auto& optics = batch.optics;
        set_uniform(program, "u_lodFade", batch.fade);
        set_uniform(program, "u_baseFactor", glm::make_vec4(material.base_color.data()));
        set_uniform(program,
                    "u_emissiveFactor",
                    glm::make_vec3(material.emissive.data()) * material.emission_intensity);
        set_uniform(program,
                    "u_glass",
                    optics.transmission,
                    optics.ior,
                    optics.thickness,
                    optics.attenuation_distance);
        set_uniform(program, "u_attenuation", glm::make_vec3(optics.attenuation_color.data()));
        set_uniform(program, "u_roughnessFactor", optics.roughness);
        const auto mesh = Resources::mesh_names(batch.geometry);
        set_uniform(program, "u_runtimeBase", mesh.base != 0);
        set_uniform(program, "u_runtimeEmission", mesh.emission != 0);
        if (mesh.base) {
            glBindTextureUnit(1, mesh.base);
            glBindSampler(1, 0);
        }
        if (mesh.emission) {
            glBindTextureUnit(2, mesh.emission);
            glBindSampler(2, 0);
        }
        glBindVertexArray(mesh.vao);
        for (const auto& model : batch.models) {
            const glm::mat3 linear(model);
            const float determinant = glm::determinant(linear);
            if (!std::isfinite(determinant) || determinant == 0)
                continue;
            glFrontFace(determinant < 0 ? GL_CW : GL_CCW);
            set_uniform(program, "u_model", model);
            set_uniform(program, "u_normal", glm::transpose(glm::inverse(linear)));
            if (auto* capture = GBufferDiagnosticCapture::Current()) {
                const bool missing = batch.mesh_path.empty() && batch.generated_mesh.empty();
                capture->write_current({.mesh_path = batch.mesh_path,
                                        .shader_variant = "glass_oit",
                                        .chunk = {},
                                        .lod = batch.lod,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = missing ? DiagnosticProvenance::Unsupported
                                                              : DiagnosticProvenance::Mesh,
                                        .generated_mesh = batch.generated_mesh});
            }
            AttributedGl::Submit(glDrawElements,
                                 GLenum{GL_TRIANGLES},
                                 static_cast<GLsizei>(batch.indices),
                                 GLenum{GL_UNSIGNED_INT},
                                 nullptr);
        }
    }
    glFrontFace(static_cast<GLenum>(front));
    glCullFace(static_cast<GLenum>(cull));
}

} // namespace

GlassInputs glass_inputs(const RenderContext& ctx,
                         RenderResourceRegistry& registry,
                         u32 legacy_pane,
                         GeometryHandle pane) {
    auto inputs = draw_inputs(ctx, registry);
    auto& shared = inputs.shared;
    if (!ctx.fullscreen.quad && !ctx.fullscreen.scene.target && ctx.lit_scene_depth &&
        Resources::name(registry, shared.scene.depth) != ctx.lit_scene_depth.id)
        shared.scene.depth =
            Resources::import_depth(registry, "glass.depth", ctx.lit_scene_depth.id);
    if (!pane)
        pane = Resources::import_geometry(registry, "glass.pane", legacy_pane);
    return {shared, pane, inputs.motion};
}

bool GlassStorage::create_targets(GLuint shared_depth, GLuint offered) {
    using namespace Gl;
    auto make_target = [&](GLenum ifmt, const char* name) {
        GLuint t = 0;
        glGenTextures(1, &t);
        if (!t)
            return t;
        glBindTexture(GL_TEXTURE_2D, t);
        glTexStorage2D(GL_TEXTURE_2D,
                       1,
                       ifmt,
                       static_cast<GLsizei>(extent.width),
                       static_cast<GLsizei>(extent.height)); // match internal lighting depth
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        Gl::label_gl_object(GL_TEXTURE, t, name);
        return t;
    };
    // The reveal target may reuse a same-shape texture whose lifetime ends before this pass
    // starts (the frame graph's transient target plan); it is cleared before every use.
    m_reveal_borrowed = offered != 0;
    if (m_reveal_borrowed) {
        GlassRevealDonor donor;
        donor.is_texture = glIsTexture(offered) == GL_TRUE;
        if (donor.is_texture) {
            // Direct queries preserve texture bindings. Query failures leave zero
            // metadata, which is refused by the same policy as known mismatches.
            glGetTextureParameteriv(offered, GL_TEXTURE_TARGET, &donor.target);
            if (donor.target == GL_TEXTURE_2D) {
                glGetTextureLevelParameteriv(offered, 0, GL_TEXTURE_WIDTH, &donor.width);
                glGetTextureLevelParameteriv(offered, 0, GL_TEXTURE_HEIGHT, &donor.height);
                glGetTextureLevelParameteriv(
                    offered, 0, GL_TEXTURE_INTERNAL_FORMAT, &donor.internal_format);
                glGetTextureParameteriv(offered, GL_TEXTURE_MIN_FILTER, &donor.min_filter);
                glGetTextureParameteriv(offered, GL_TEXTURE_MAG_FILTER, &donor.mag_filter);
            }
        }
        if (const char* mismatch = GlassRevealDonorMismatch(
                donor, static_cast<GLint>(extent.width), static_cast<GLint>(extent.height))) {
            LUMINUMBRA_CORE_ERROR(
                "glass_oit: borrowed reveal texture {} refused: {} mismatch", offered, mismatch);
            m_reveal_borrowed = false;
        }
    }
    m_accum_tex = make_target(GL_RGBA16F, "oit.accum");
    m_reveal_tex = m_reveal_borrowed ? offered : make_target(GL_R16F, "oit.reveal");
    if (!m_accum_tex || !m_reveal_tex)
        return false;
    glGenFramebuffers(1, &m_fbo);
    if (!m_fbo)
        return false;
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_accum_tex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_reveal_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, shared_depth);
    Gl::label_gl_object(GL_FRAMEBUFFER, m_fbo, "oit.fbo");
    bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (RetryGlassRevealAttachment(m_reveal_borrowed, complete)) {
        LUMINUMBRA_CORE_ERROR(
            "glass_oit: borrowed reveal attachment incomplete; using private texture");
        m_reveal_borrowed = false;
        m_reveal_tex = make_target(GL_R16F, "oit.reveal");
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_reveal_tex, 0);
        complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    if (!complete) {
        LUMINUMBRA_CORE_ERROR("glass_oit: MRT FBO incomplete; OIT disabled");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

GlassTargets::GlassTargets() = default;

GlassTargets::~GlassTargets() {
    reset();
}

void GlassTargets::reset() {
    if (handle_)
        glass_targets().retire(std::exchange(handle_, {}));
    offer_ = 0;
    incomplete_.reset();
}

bool GlassTargets::borrowed() const {
    const auto* storage = glass_targets().find(handle_);
    return storage && storage->m_reveal_borrowed;
}

bool GlassTargets::create(RenderResourceRegistry& resources, const LitScene& scene, Extent extent) {
    constexpr auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    const auto depth = Resources::name(resources, scene.depth);
    const auto opaque = Resources::sampled_name(resources, scene.opaque, ViewDimension::Image2D);
    if (attempted() || !extent.width || !extent.height || extent.width > maximum ||
        extent.height > maximum || !valid_depth(depth, extent) || !valid_image(opaque, extent))
        return false;
    auto storage = std::make_unique<GlassStorage>();
    storage->depth = scene.depth;
    storage->extent = extent;
    // The opaque snapshot remains live through accumulation. Even an otherwise
    // compatible texture cannot be both a sampler and the reveal attachment.
    const auto offered =
        offer_ == opaque || offer_ == Resources::name(resources, scene.color) ? 0u : offer_;
    if (!storage->create_targets(depth, offered) || !storage->ready()) {
        // As in the original pass, keep failed private textures (including
        // the current binding) until teardown. Never publish a partial MRT.
        incomplete_ = std::move(storage);
        return false;
    }
    if (storage->m_reveal_borrowed) {
        const auto raw = resources.texture("ssao_raw");
        storage->donor_handle = Resources::name(resources, raw) == offered
                                    ? raw
                                    : Resources::import_texture(resources, "glass.donor", offered);
    }
    const auto fbo = storage->m_fbo;
    handle_ = glass_targets().insert(fbo, std::move(storage));
    return static_cast<bool>(handle_);
}

bool Gl::draw_glass(const GlassAccum& draw) {
    const auto* storage = resolve_targets(draw.resources, draw.targets, draw.extent);
    const auto pane_vao = Resources::name(draw.resources, draw.pane);
    const auto opaque =
        Resources::sampled_name(draw.resources, draw.opaque, ViewDimension::Image2D);
    const auto divergence = Resources::name(draw.resources, draw.transparency.disocclusion);
    const auto depth =
        Resources::sampled_name(draw.resources, draw.sampled_depth, ViewDimension::Image2D);
    const auto motion =
        Resources::sampled_name(draw.resources, draw.motion, ViewDimension::Image2D);
    if (!storage || storage->depth != draw.depth ||
        !MaskOutputs::valid(draw.resources, draw.transparency, draw.extent) ||
        (draw.transparency &&
         (!valid_image(depth, draw.extent, true) || !valid_image(motion, draw.extent) ||
          divergence == opaque || divergence == depth || divergence == motion)) ||
        !valid_program(draw.program,
                       "glass_oit",
                       {"u_opaqueScene",
                        "u_baseColor",
                        "u_emissive",
                        "u_metallicRoughness",
                        "u_thicknessMap",
                        "u_transmissionMap",
                        "u_opaqueDepth",
                        "u_opaqueMotion"}) ||
        (!draw.meshes && draw.panes.empty()) ||
        (draw.meshes.authored && !valid_static_glass(draw.meshes.authored)) ||
        !std::ranges::all_of(draw.meshes.runtime, valid_runtime_glass) ||
        (!draw.panes.empty() &&
         (draw.panes.size() > std::numeric_limits<GLsizei>::max() || !pane_vao ||
          !glIsVertexArray(pane_vao) || !valid_stream(pane_vao, 0, 3, 6))) ||
        !valid_image(opaque, draw.extent) || opaque == storage->m_accum_tex ||
        opaque == storage->m_reveal_tex ||
        (GBufferDiagnosticCapture::Current() &&
         (!draw.diagnostic_source || draw.diagnostic_source->handle() != draw.program)))
        return false;

    glBindFramebuffer(GL_FRAMEBUFFER, storage->m_fbo);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, storage->m_fbo);
    // Disocclusion is generated later. Borrow its R8 storage for the additive
    // layer count and rejection signal until glass resolve has consumed it.
    if (divergence)
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, divergence, 0);
    constexpr auto bufs =
        std::to_array<GLenum>({GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2});
    glDrawBuffers(divergence ? 3 : 2, bufs.data());
    glViewport(
        0, 0, static_cast<GLsizei>(draw.extent.width), static_cast<GLsizei>(draw.extent.height));
    constexpr std::array<GLfloat, 4> clear_accum{};
    constexpr auto clear_reveal = std::to_array<GLfloat>({1, 1, 1, 1});
    glClearBufferfv(GL_COLOR, 0, clear_accum.data());
    glClearBufferfv(GL_COLOR, 1, clear_reveal.data());
    if (divergence) {
        glClearBufferfv(GL_COLOR, 2, clear_accum.data());
        glBlendFunci(2, GL_ONE, GL_ONE);
    }
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunci(0, GL_ONE, GL_ONE);
    glBlendFunci(1, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);

    auto program = draw.program;
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        diagnostic_attachment.emplace(storage->m_fbo,
                                      storage->m_accum_tex,
                                      DiagnosticExtent{draw.extent.width, draw.extent.height});
        program = capture->variant(draw.diagnostic_source, false)->handle();
    }
    bind_program(program);
    set_uniform(program, "u_mesh", false);
    set_uniform(program, "u_runtimeMesh", false);
    set_uniform(program, "u_lodFade", 0);
    set_uniform(program, "u_view", draw.view);
    set_uniform(program, "u_projection", draw.projection);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, opaque);
    set_uniform(program, "u_opaqueScene", 0);
    set_uniform(program, "u_trackGlass", divergence != 0);
    set_uniform(program, "u_opaqueDepth", divergence ? 6 : 0);
    set_uniform(program, "u_opaqueMotion", divergence ? 7 : 0);
    if (divergence) {
        glBindTextureUnit(6, depth);
        glBindTextureUnit(7, motion);
        set_uniform(program, "u_previousViewProjection", draw.previous_view_projection);
        set_uniform(program, "u_transformsChanged", draw.transforms_changed);
    }
    set_uniform(program, "u_screenSize", Vec2(draw.extent.width, draw.extent.height));
    set_uniform(program, "u_cameraPos", draw.camera);
    set_uniform(program, "u_refractionStrength", .35f);
    GlassPaneBindings diagnostic_pane_locations;
    const auto& pane_loc = pane_locations(
        program == draw.program ? draw.bindings : diagnostic_pane_locations, program);
    if (!draw.panes.empty())
        glBindVertexArray(pane_vao);
    for (const GlassPaneItem& pane : draw.panes) {
        glUniformMatrix4fv(pane_loc[kPaneModel], 1, GL_FALSE, &pane.model[0][0]);
        glUniform3fv(pane_loc[kPaneTint], 1, &pane.tint[0]);
        glUniform1f(pane_loc[kPaneThickness], pane.thickness);
        glUniform1f(pane_loc[kPaneOpacity], pane.opacity);
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            capture->write_current({.mesh_path = {},
                                    .shader_variant = "glass_oit",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::Forward,
                                    .provenance = DiagnosticProvenance::Mesh,
                                    .generated_mesh = "glass/unit-pane"});
        }
        AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLES}, 0, 6);
    }
    if (draw.meshes.authored)
        draw_static_glass(draw.meshes.authored, program);
    if (!draw.meshes.runtime.empty())
        draw_runtime_glass(draw.meshes.runtime, program);
    glBindVertexArray(0);
    if (divergence) {
        diagnostic_attachment.reset();
        glDrawBuffers(2, bufs.data());
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, 0, 0);
    }
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool Gl::resolve_glass(const GlassResolve& draw) {
    const auto* storage = resolve_targets(draw.resources, draw.targets, draw.extent);
    const auto quad = Resources::name(draw.resources, draw.quad);
    const auto destination = Resources::name(draw.resources, draw.destination);
    if (!storage || !MaskOutputs::valid(draw.resources, draw.transparency, draw.extent) ||
        !valid_program(
            draw.program, "glass_oit_resolve", {"u_accum", "u_reveal", "u_divergence"}) ||
        !quad || !glIsVertexArray(quad) || !valid_stream(quad, 0, draw.preserve_alpha ? 2 : 3, 4) ||
        !valid_stream(quad, 1, 2, 4) || !valid_destination(destination, *storage))
        return false;

    glBindFramebuffer(GL_FRAMEBUFFER, destination);
    glViewport(
        0, 0, static_cast<GLsizei>(draw.extent.width), static_cast<GLsizei>(draw.extent.height));
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    // The inspection host publishes the opaque depth coverage in destination alpha.
    if (draw.preserve_alpha)
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    else
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    bind_program(draw.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, storage->m_accum_tex);
    set_uniform(draw.program, "u_accum", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, storage->m_reveal_tex);
    set_uniform(draw.program, "u_reveal", 1);
    set_uniform(draw.program, "u_divergence", draw.transparency ? 2 : 0);
    if (draw.transparency)
        glBindTextureUnit(2, Resources::name(draw.resources, draw.transparency.disocclusion));
    glBindVertexArray(quad);
    {
        MaskOutputs masks(draw.resources, draw.transparency);
        AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
    }
    glBindVertexArray(0);
    if (draw.preserve_alpha)
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}
} // namespace Luminumbra::Rendering::Rhi
