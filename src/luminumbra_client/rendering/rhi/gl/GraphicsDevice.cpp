#include "../GraphicsDevice.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../RenderContext.h"
#include "../AtlasBake.h"
#include "../DecalBoxDraw.h"
#include "../FoliageDraw.h"
#include "../GBufferDraw.h"
#include "../ParticleDraw.h"
#include "../PassResources.h"
#include "../Program.h"
#include "../SceneDraw.h"
#include "../ShadowDraw.h"
#include "../StaticDraw.h"
#include "../WaterDraw.h"
#include "../WaterfallDraw.h"
#include "Compute.h"
#include "Resources.h"
#include "UiCommands.h"

#include <array>
#include <glad/glad.h>
#include <limits>
#include <utility>

namespace Luminumbra::Rendering {
Rhi::FullscreenInputs RenderContext::fullscreen_inputs() const {
    return fullscreen;
}
} // namespace Luminumbra::Rendering

namespace Luminumbra::Rendering::Rhi {
namespace {

// The caller supplies the depth-test enable state. Every frame changes the depth
// mask and clear value; only the sky depth test also changes the function and range.
class LightingDepthState {
public:
    LightingDepthState(GLboolean enabled, bool sky_depth_test)
        : enabled_(enabled)
        , saved_(sky_depth_test) {
        glGetBooleanv(GL_DEPTH_WRITEMASK, &mask_);
        glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear_);
        if (saved_) {
            glGetIntegerv(GL_DEPTH_FUNC, &function_);
            glGetDoublev(GL_DEPTH_RANGE, range_.data());
        }
    }
    LightingDepthState(const LightingDepthState&) = delete;
    LightingDepthState& operator=(const LightingDepthState&) = delete;
    ~LightingDepthState() {
        if (enabled_) {
            glEnable(GL_DEPTH_TEST);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthMask(mask_);
        glClearDepth(clear_);
        if (!saved_) {
            return;
        }
        glDepthFunc(static_cast<GLenum>(function_));
        glDepthRange(range_[0], range_[1]);
    }

private:
    GLboolean enabled_ = GL_FALSE;
    bool saved_ = false;
    GLboolean mask_ = GL_TRUE;
    GLint function_ = GL_LESS;
    std::array<GLdouble, 2> range_{};
    GLdouble clear_ = 1.0;
};

// Only the opt-in draw touches attachment one. Save at most 32 draw-buffer slots.
class ContributionAttachment {
public:
    ContributionAttachment(GLuint framebuffer, GLuint texture)
        : framebuffer_(framebuffer) {
        if (texture == 0 || framebuffer_ == 0) {
            return;
        }
        glGetIntegerv(GL_MAX_DRAW_BUFFERS, &count_);
        GLint occupied = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT1,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                              &occupied);
        if (count_ < 2 || count_ > static_cast<GLint>(buffers_.size()) || occupied != GL_NONE) {
            return;
        }
        for (GLint index = 0; index < count_; ++index) {
            GLint buffer = 0;
            glGetIntegerv(GL_DRAW_BUFFER0 + static_cast<GLenum>(index), &buffer);
            buffers_[static_cast<std::size_t>(index)] = static_cast<GLenum>(buffer);
        }
        glGetBooleani_v(GL_COLOR_WRITEMASK, 1, mask_.data());
        blend_ = glIsEnabledi(GL_BLEND, 1);
        glDisablei(GL_BLEND, 1);
        // Initialize every texel, even when the submitted draw is scissored or clipped.
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, nullptr);
        attached_ = true;
        // The capture fills every texel of the fullscreen quad even if the caller left GL_LINE.
        glGetIntegerv(GL_POLYGON_MODE, polygon_.data());
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glFramebufferTexture2D(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, texture, 0);
        constexpr std::array<GLenum, 2> outputs = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        glDrawBuffers(static_cast<GLsizei>(outputs.size()), outputs.data());
        glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        ready_ = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (!ready_) {
            detach();
        }
    }
    ~ContributionAttachment() {
        detach();
    }
    bool ready() const {
        return ready_;
    }
    void detach() {
        if (!attached_) {
            return;
        }
        GLint previous = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
        glDrawBuffers(count_, buffers_.data());
        glColorMaski(1, mask_[0], mask_[1], mask_[2], mask_[3]);
        if (blend_ == GL_TRUE) {
            glEnablei(GL_BLEND, 1);
        } else {
            glDisablei(GL_BLEND, 1);
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous));
        glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygon_[0]));
        attached_ = false;
    }

private:
    GLuint framebuffer_;
    GLint count_ = 0;
    std::array<GLint, 2> polygon_{};
    std::array<GLenum, 32> buffers_{};
    std::array<GLboolean, 4> mask_{};
    GLboolean blend_ = GL_FALSE;
    bool attached_ = false;
    bool ready_ = false;
};
// GL 4.5 guarantees sixteen fragment units. Unit nine remains unused in lighting.
constexpr Capabilities kCapabilities{Backend::Gl, 16, true};
constexpr auto max_extent = static_cast<u32>(std::numeric_limits<GLsizei>::max());
bool valid_extent(Extent e) {
    return e.width && e.height && e.width <= max_extent && e.height <= max_extent;
}
GLsizei size(u32 n) {
    return static_cast<GLsizei>(n);
}
void viewport(Extent e) {
    glViewport(0, 0, size(e.width), size(e.height));
}

using Bindings = std::array<Gl::TextureBinding, kCapabilities.fragment_texture_slots>;
struct ResolvedDraw {
    GLuint target, geometry;
    GLuint disocclusion = 0;
    Bindings textures{};
    GLuint output = 0, copy_to = 0, depth_source = 0, second_color = 0, snapshot = 0, retained = 0;
};

bool resolve_textures(const RenderResourceRegistry& registry,
                      const ExpectedLayout* layout,
                      std::span<const SampledTexture> textures,
                      Bindings& bindings) {
    using Gl::Resources;
    if (!layout || textures.size() > bindings.size() || layout->samplers.size() != textures.size())
        return false;
    unsigned used = 0;
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const auto& input = textures[i];
        const auto& expected = layout->samplers[i];
        auto& b = bindings[i];
        const int unit = input.binding == -1 ? static_cast<int>(i) : input.binding;
        if (unit < 0 || static_cast<unsigned>(unit) >= kCapabilities.fragment_texture_slots ||
            (used & (1u << unit)) || (expected.unit >= 0 && unit != expected.unit))
            return false;
        used |= 1u << unit;
        b.unit = static_cast<unsigned>(unit);
        SamplerType type;
        switch (input.dimension) {
            case ViewDimension::Image2D:
                b.target = GL_TEXTURE_2D;
                type = SamplerType::Sampler2D;
                break;
            case ViewDimension::Volume3D:
                b.target = GL_TEXTURE_3D;
                type = SamplerType::Sampler3D;
                break;
            case ViewDimension::Array2D:
                b.target = GL_TEXTURE_2D_ARRAY;
                type = SamplerType::Sampler2DArray;
                break;
            default:
                return false;
        }
        if (input.name != expected.name || type != expected.type)
            return false;
        if (input.texture) {
            b.image = Resources::sampled_name(registry, input.texture, input.dimension);
            if (!b.image)
                b.image = Gl::sampled_image_name(input.texture, input.dimension);
            if (!b.image)
                return false;
        } else if (!input.allow_unbound)
            return false;
    }
    return true;
}

bool resolve(const Draw& draw, ResolvedDraw& r) {
    using Gl::Resources;
    const auto& registry = draw.resources;
    const auto* present = std::get_if<Presentation>(&draw.state);
    const auto* dome = std::get_if<Dome>(&draw.state);
    const bool implicit = (present && present->window) || (dome && dome->inherited_target);
    r.target = Resources::name(registry, draw.target);
    r.geometry = Resources::name(registry, draw.geometry);
    if ((implicit ? static_cast<bool>(draw.target) : !r.target) || !r.geometry ||
        !valid_extent({draw.width, draw.height}))
        return false;

    if (!Gl::MaskOutputs::valid(registry, draw.transparency, {draw.width, draw.height}))
        return false;
    const auto* layout = declared_layout(draw.program);
    if (!resolve_textures(registry, layout, draw.textures, r.textures))
        return false;
    if (const auto* state = std::get_if<Resolve>(&draw.state)) {
        r.output = Resources::sampled_name(registry, state->output, ViewDimension::Image2D);
        r.copy_to = Resources::name(registry, state->copy_to);
        if (!r.output || !r.copy_to || r.copy_to == r.target || !valid_extent(state->copy_extent))
            return false;
        if (state->depth_history) {
            r.second_color =
                Resources::sampled_name(registry, state->depth_history, ViewDimension::Image2D);
            if (!r.second_color || r.second_color == r.output)
                return false;
        }
        if (state->disocclusion) {
            r.disocclusion =
                Resources::sampled_name(registry, state->disocclusion, ViewDimension::Image2D);
            if (!r.disocclusion || draw.textures.size() != 8 ||
                draw.textures.back().name != "u_disocclusion" ||
                draw.textures.back().texture != state->disocclusion)
                return false;
            const TransparencyMasks masks{
                draw.textures[5].texture, draw.textures[6].texture, state->disocclusion};
            if (!Gl::MaskOutputs::valid(registry, masks, state->copy_extent))
                return false;
            for (const auto& binding : draw.textures.first(draw.textures.size() - 1))
                if (binding.texture == state->disocclusion)
                    return false;
        }
        for (const auto& b : r.textures)
            if (r.output == b.image || (r.second_color && r.second_color == b.image))
                return false;
    }
    if (const auto* state = std::get_if<Deferred>(&draw.state)) {
        if (state->retained_array) {
            r.retained =
                Resources::sampled_name(registry, state->retained_array, ViewDimension::Array2D);
            if (!r.retained)
                return false;
        }
        if (state->copy_depth_from) {
            r.depth_source = Resources::name(registry, state->copy_depth_from);
            if (!r.depth_source || r.depth_source == r.target)
                return false;
        }
        if (state->second_color || state->second_output_program) {
            r.second_color =
                Resources::sampled_name(registry, state->second_color, ViewDimension::Image2D);
            const auto* variant = declared_layout(state->second_output_program);
            if (!r.second_color || !variant || variant->pass_name != layout->pass_name)
                return false;
        }
    }
    if (const auto* state = std::get_if<Overlay>(&draw.state); state && state->snapshot) {
        r.snapshot = Resources::sampled_name(registry, state->snapshot, ViewDimension::Image2D);
        if (!r.snapshot || r.snapshot != r.textures.front().image)
            return false;
    }
    if (const auto* state = std::get_if<Overlay>(&draw.state); state && state->retained_position) {
        r.retained =
            Resources::sampled_name(registry, state->retained_position, ViewDimension::Image2D);
        if (!r.retained)
            return false;
    }
    if (const auto* state = std::get_if<ClearColor>(&draw.state)) {
        if (state->exit_binding >= kCapabilities.fragment_texture_slots ||
            (state->restore_viewport.width && !valid_extent(state->restore_viewport)))
            return false;
    }
    return true;
}

void submit(const Draw& draw, const ResolvedDraw& r, ProgramHandle program) {
    bind_program(program);
    // Preserve the legacy bindings of two link-time inactive samplers.
    if (std::holds_alternative<Deferred>(draw.state)) {
        glActiveTexture(GL_TEXTURE7);
        glBindTexture(GL_TEXTURE_2D_ARRAY, r.retained);
        set_uniform(program, "u_terrainTextures", 7);
    } else if (std::holds_alternative<Overlay>(draw.state) && !r.snapshot) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, r.retained);
        set_uniform(program, "gPosition", 2);
    }
    const bool dome = std::holds_alternative<Dome>(draw.state);
    for (std::size_t i = 0; i < draw.textures.size(); ++i) {
        const auto& b = r.textures[i];
        if (dome && !b.image)
            continue;
        glActiveTexture(GL_TEXTURE0 + b.unit);
        glBindTexture(b.target, b.image);
        set_uniform(program, draw.textures[i].name, static_cast<int>(b.unit));
    }
    for (const auto& p : draw.parameters)
        std::visit([&](const auto& value) { set_uniform(program, p.name, value); }, p.value);
    draw.write(program);
    glBindVertexArray(r.geometry);
    AttributedGl::Submit(
        glDrawArrays, dome ? GLenum{GL_TRIANGLES} : GLenum{GL_TRIANGLE_STRIP}, 0, dome ? 36 : 4);
    glBindVertexArray(0);
    if (draw.binding_exit == BindingExit::Unbind) {
        for (std::size_t i = draw.textures.size(); i > 0; --i) {
            const auto& b = r.textures[i - 1];
            if (dome && !b.image)
                continue;
            glActiveTexture(GL_TEXTURE0 + b.unit);
            glBindTexture(b.target, 0);
        }
    } else if (const auto* state = std::get_if<ClearColor>(&draw.state))
        glActiveTexture(GL_TEXTURE0 + state->exit_binding);
    else
        glActiveTexture(GL_TEXTURE0);
}

void copy_snapshot(GLuint source, GLuint image, Extent e) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, source);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindTexture(GL_TEXTURE_2D, image);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size(e.width), size(e.height));
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}
void clear_destination() {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void encode(const Draw& draw, const ResolvedDraw& r, Blend blend) {
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    viewport({draw.width, draw.height});
    const GLboolean depth = glIsEnabled(GL_DEPTH_TEST);
    glDisable(GL_DEPTH_TEST);
    const GLboolean enabled = glIsEnabled(GL_BLEND);
    glEnable(GL_BLEND);
    // Light shafts and aerial haze affect radiance without covering the dome.
    if (blend == Blend::Additive)
        glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
    else
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    {
        Gl::MaskOutputs masks(draw.resources, draw.transparency);
        submit(draw, r, draw.program);
    }
    if (!enabled)
        glDisable(GL_BLEND);
    if (depth)
        glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
void encode(const Draw& draw, const ResolvedDraw& r, ClearColor state) {
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    if (state.set_viewport)
        viewport({draw.width, draw.height});
    glClear(GL_COLOR_BUFFER_BIT);
    submit(draw, r, draw.program);
    if (state.restore_viewport.width)
        viewport(state.restore_viewport);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void encode(const Draw& draw, const ResolvedDraw& r, Resolve state) {
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, r.target);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    const auto depth = glIsEnabled(GL_DEPTH_TEST);
    const auto blend = glIsEnabled(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    if (r.disocclusion) {
        // Generate correspondence at render resolution even when upscaling.
        // Unbind the last input until the attachment has been replaced.
        auto mask = r;
        mask.textures[draw.textures.size() - 1].image = 0;
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r.disocclusion, 0);
        viewport(state.copy_extent);
        bind_program(draw.program);
        set_uniform(draw.program, "u_resolveMode", 1);
        submit(draw, mask, draw.program);
        set_uniform(draw.program, "u_resolveMode", 0);
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r.output, 0);
    if (r.second_color) {
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, r.second_color, 0);
        constexpr auto outputs =
            std::to_array<GLenum>({GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1});
        glDrawBuffers(static_cast<GLsizei>(outputs.size()), outputs.data());
    }
    viewport({draw.width, draw.height});
    submit(draw, r, draw.program);
    if (r.second_color) {
        // The feedback copy and the private alpha pass must leave depth intact.
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r.target);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r.copy_to);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, r.copy_to);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glBlitFramebuffer(0,
                      0,
                      size(draw.width),
                      size(draw.height),
                      0,
                      0,
                      size(state.copy_extent.width),
                      size(state.copy_extent.height),
                      GL_COLOR_BUFFER_BIT,
                      GL_NEAREST);
    if (r.disocclusion) {
        // Scene alpha has reached its consumer. Only the private history alpha
        // can now carry the depth and composition sign into the next frame.
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r.target);
        std::array<GLboolean, 4> mask{};
        glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask.data());
        glColorMaski(0, GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        set_uniform(draw.program, "u_resolveMode", 2);
        submit(draw, r, draw.program);
        set_uniform(draw.program, "u_resolveMode", 0);
        glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    }
    if (depth)
        glEnable(GL_DEPTH_TEST);
    if (blend)
        glEnable(GL_BLEND);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void encode(const Draw& draw, const ResolvedDraw& r, Deferred state) {
    const LightingDepthState depth_state(state.depth_enabled, r.depth_source != 0);
    glDisable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    viewport({draw.width, draw.height});
    glDepthMask(GL_TRUE);
    glClearDepth(0.0);
    if (r.depth_source) {
        constexpr std::array<GLfloat, 4> zero = {};
        glClearBufferfv(GL_COLOR, 0, zero.data());
        glBlitNamedFramebuffer(r.depth_source,
                               r.target,
                               0,
                               0,
                               size(draw.width),
                               size(draw.height),
                               0,
                               0,
                               size(draw.width),
                               size(draw.height),
                               GL_DEPTH_BUFFER_BIT,
                               GL_NEAREST);
        // Reversed-Z sky is zero. Only shade samples with positive depth.
        glDepthRange(0.0, 0.0);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_FALSE);
        glEnable(GL_DEPTH_TEST);
    } else
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    ContributionAttachment contribution(r.target, r.second_color);
    submit(draw, r, contribution.ready() ? state.second_output_program : draw.program);
    contribution.detach();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void encode(const Draw& draw, const ResolvedDraw& r, Dome state) {
    if (!state.inherited_target) {
        glBindFramebuffer(GL_FRAMEBUFFER, r.target);
        viewport({draw.width, draw.height});
    }
    const bool blend = state.reduced && glIsEnabled(GL_BLEND);
    if (state.reduced) {
        if (blend)
            glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
    }
    glDepthFunc(GL_GEQUAL);
    if (state.cull_enabled)
        glDisable(GL_CULL_FACE);
    submit(draw, r, draw.program);
    if (state.cull_enabled)
        glEnable(GL_CULL_FACE);
    glDepthFunc(GL_GREATER);
    if (blend)
        glEnable(GL_BLEND);
}

void encode(const Draw& draw, const ResolvedDraw& r, Composite) {
    const auto blend = glIsEnabled(GL_BLEND);
    if (blend)
        glDisable(GL_BLEND);
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    viewport({draw.width, draw.height});
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    submit(draw, r, draw.program);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    if (blend)
        glEnable(GL_BLEND);
}

void encode(const Draw& draw, const ResolvedDraw& r, Overlay) {
    if (r.snapshot)
        copy_snapshot(r.target, r.snapshot, {draw.width, draw.height});
    glBindFramebuffer(GL_FRAMEBUFFER, r.target);
    if (r.snapshot) {
        viewport({draw.width, draw.height});
        glDisable(GL_BLEND);
    }
    glDisable(GL_DEPTH_TEST);
    // Weather and lightning replace RGB across the frame. Preserve the grade
    // mask without changing writes to the diagnostic attachment.
    std::array<GLboolean, 4> mask{};
    glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask.data());
    glColorMaski(0, mask[0], mask[1], mask[2], GL_FALSE);
    {
        Gl::MaskOutputs masks(draw.resources, draw.transparency);
        submit(draw, r, draw.program);
    }
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    glEnable(GL_DEPTH_TEST);
    if (r.snapshot)
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// Blends by alpha and keeps the stored alpha, then restores the blend of the first output.
void composite_over(const Draw& draw, const ResolvedDraw& r) {
    constexpr std::array functions{
        GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_ALPHA};
    std::array<GLint, 4> function{};
    for (std::size_t i = 0; i < functions.size(); ++i)
        glGetIntegeri_v(functions[i], 0, &function[i]);
    GLint equation = 0, alpha_equation = 0;
    glGetIntegeri_v(GL_BLEND_EQUATION_RGB, 0, &equation);
    glGetIntegeri_v(GL_BLEND_EQUATION_ALPHA, 0, &alpha_equation);
    glEnablei(GL_BLEND, 0);
    glBlendFuncSeparatei(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    glBlendEquationSeparatei(0, GL_FUNC_ADD, GL_FUNC_ADD);
    submit(draw, r, draw.program);
    glDisablei(GL_BLEND, 0);
    glBlendFuncSeparatei(0,
                         static_cast<GLenum>(function[0]),
                         static_cast<GLenum>(function[1]),
                         static_cast<GLenum>(function[2]),
                         static_cast<GLenum>(function[3]));
    glBlendEquationSeparatei(0, static_cast<GLenum>(equation), static_cast<GLenum>(alpha_equation));
}

void encode(const Draw& draw, const ResolvedDraw& r, Presentation state) {
    const auto depth = glIsEnabled(GL_DEPTH_TEST);
    const auto blend = glIsEnabled(GL_BLEND);
    const auto cull = glIsEnabled(GL_CULL_FACE);
    GLint saved[4]{};
    glGetIntegerv(GL_VIEWPORT, saved);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r.target);
    if (!state.over)
        clear_destination();
    viewport({draw.width, draw.height});
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    if (state.over)
        composite_over(draw, r);
    else
        submit(draw, r, draw.program);
    if (depth)
        glEnable(GL_DEPTH_TEST);
    if (blend)
        glEnable(GL_BLEND);
    if (cull)
        glEnable(GL_CULL_FACE);
    glViewport(saved[0], saved[1], saved[2], saved[3]);
}

bool bind_blit(const Blit& b) {
    const auto source = Gl::Resources::name(b.resources, b.source);
    const auto dest = Gl::Resources::name(b.resources, b.destination);
    if (!valid_extent(b.from) || !valid_extent(b.to) || !source || source == dest ||
        (b.window ? static_cast<bool>(b.destination) : !dest))
        return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dest);
    return true;
}

class GlDevice final : public Device, private CommandEncoder {
public:
    Capabilities capabilities() const override {
        return kCapabilities;
    }
    CommandEncoder& graphics() override {
        return *this;
    }

private:
    bool dispatch(const ComputeDispatch& command) override {
        return Gl::dispatch(command);
    }

    bool draw(const Draw& command) override {
        ResolvedDraw resolved;
        if (!resolve(command, resolved))
            return false;
        std::visit([&](auto state) { encode(command, resolved, state); }, command.state);
        return true;
    }
    bool draw_shadow(const ShadowDraw& command) override {
        return Gl::draw_shadow(command);
    }
    bool draw_local_shadow(const LocalShadowDraw& command) override {
        return Gl::draw_local_shadow(command);
    }
    bool draw_static(const StaticBatch& batch) override {
        return Gl::draw_static(batch);
    }
    void prepare_static_casters(StaticResources& resources,
                                std::span<const StaticCasterGroup> groups) override {
        Gl::prepare_static_casters(resources, groups);
    }
    bool draw_static_casters(const StaticCasterBatch& batch) override {
        return Gl::draw_static_casters(batch);
    }
    FoliageResult draw_foliage(const FoliageDraw& command) override {
        return valid_extent(command.extent) ? Gl::draw_foliage(command) : FoliageResult{};
    }
    bool draw_scene(const SceneDraw& command) override {
        Bindings bindings{};
        if (!resolve_textures(
                command.resources, declared_layout(command.program), command.textures, bindings))
            return false;
        return Gl::draw_scene(command, std::span(bindings).first(command.textures.size()));
    }
    bool draw_particles(const ParticleDraw& command) override {
        Bindings bindings{};
        const auto* layout = declared_layout(command.program);
        if (!valid_extent(command.extent) || !layout || layout->pass_name != "magical_particles" ||
            !resolve_textures(command.resources, layout, command.textures, bindings))
            return false;
        return Gl::draw_particles(command, std::span(bindings).first(command.textures.size()));
    }
    bool draw_waterfalls(const WaterfallDraw& command) override {
        return valid_extent(command.extent) && Gl::draw_waterfalls(command);
    }
    WaterResult draw_water(const WaterDraw& command) override {
        Bindings bindings{};
        if (!valid_extent(command.extent) ||
            !resolve_textures(
                command.resources, declared_layout(command.program), command.textures, bindings))
            return {};
        Bindings motion_bindings{};
        std::span<const Gl::TextureBinding> motion_inputs{};
        if (command.motion.program || command.motion.motion_vectors) {
            if (!command.motion.program || !command.motion.target ||
                !command.motion.motion_vectors ||
                !resolve_textures(command.resources,
                                  declared_layout(command.motion.program),
                                  command.motion.textures,
                                  motion_bindings))
                return {};
            motion_inputs = std::span(motion_bindings).first(command.motion.textures.size());
        }
        return Gl::draw_water(
            command, std::span(bindings).first(command.textures.size()), motion_inputs);
    }
    BakedAtlas bake_atlas(const AtlasBake& command, std::string& error) override {
        return Gl::bake_atlas(command, error);
    }
    u32 draw_decal_boxes(const DecalBoxes& command) override {
        return command.storage.submit(command);
    }
    bool begin_gbuffer(const GBufferBegin& command) override {
        return Gl::begin_gbuffer(command);
    }
    bool bind_gbuffer(const GBufferProgram& command) override {
        return Gl::bind_gbuffer(command);
    }
    bool draw_skinned(const SkinnedDraw& command) override {
        return Gl::draw_skinned(command);
    }
    bool draw_skinned_caster(const SkinnedCasterDraw& command) override {
        return Gl::draw_skinned_caster(command);
    }
    bool draw_instances(const InstanceDraw& command) override {
        return Gl::draw_instances(command);
    }
    bool draw_casters(const CasterDraw& command) override {
        return Gl::draw_casters(command);
    }
    bool draw_impostors(const ImpostorDraw& command) override {
        return Gl::draw_impostors(command);
    }
    bool draw_glass(const GlassAccum& command) override {
        return Gl::draw_glass(command);
    }
    bool resolve_glass(const GlassResolve& command) override {
        return Gl::resolve_glass(command);
    }
    bool draw_ui(const UiDraw& d) override {
        using Gl::Resources;
        const auto vao = Resources::name(d.resources, d.geometry);
        const auto target = Resources::name(d.resources, d.target);
        const auto image = Resources::sampled_name(d.resources, d.image, ViewDimension::Image2D);
        const auto mask = Resources::sampled_name(d.resources, d.mask, ViewDimension::Image2D);
        if (!Gl::program_name(d.program) || !vao || d.index_count <= 0 || d.first_index < 0 ||
            (d.window ? static_cast<bool>(d.target) : !target) || (d.image && !image) ||
            (d.mask && (!mask || !image)))
            return false;
        if (mask) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, mask);
            glActiveTexture(GL_TEXTURE0);
        }
        if (!d.keep_image)
            glBindTexture(GL_TEXTURE_2D, image);
        glBindVertexArray(vao);
        AttributedGl::Submit(glDrawElements,
                             GLenum{GL_TRIANGLES},
                             d.index_count,
                             GLenum{GL_UNSIGNED_INT},
                             reinterpret_cast<const void*>(
                                 static_cast<std::uintptr_t>(d.first_index) * sizeof(GLuint)));
        glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_2D, 0);
        return true;
    }
    bool clear_ui(const UiClear& command) override {
        return Gl::clear_ui(command);
    }
    bool copy_ui(const UiCopy& command) override {
        return Gl::copy_ui(command);
    }
    bool present(const Blit& b) override {
        if (!bind_blit(b))
            return false;
        clear_destination();
        glBlitFramebuffer(0,
                          0,
                          size(b.from.width),
                          size(b.from.height),
                          0,
                          0,
                          size(b.to.width),
                          size(b.to.height),
                          GL_COLOR_BUFFER_BIT,
                          GL_LINEAR);
        return true;
    }
    bool copy_depth(const Blit& b, bool already_copied) override {
        if (b.window || !bind_blit(b))
            return false;
        if (!already_copied)
            glBlitFramebuffer(0,
                              0,
                              size(b.from.width),
                              size(b.from.height),
                              0,
                              0,
                              size(b.to.width),
                              size(b.to.height),
                              GL_DEPTH_BUFFER_BIT,
                              GL_NEAREST);
        return true;
    }
    bool copy_color(const RenderResourceRegistry& registry,
                    TargetHandle src,
                    TextureHandle dst,
                    Extent extent) override {
        const auto source = Gl::Resources::name(registry, src);
        const auto image = Gl::Resources::sampled_name(registry, dst, ViewDimension::Image2D);
        if (!source || !image || !valid_extent(extent))
            return false;
        copy_snapshot(source, image, extent);
        return true;
    }
};
// Null means OpenGL. Render thread only, like the device itself.
Device*& scoped_device() {
    static Device* device = nullptr;
    return device;
}
} // namespace
Device& current_device() {
    static GlDevice device;
    return scoped_device() ? *scoped_device() : device;
}
DeviceScope::DeviceScope(Device& device)
    : previous_(std::exchange(scoped_device(), &device)) {
    exchange_uniform_receiver(device.uniforms());
    PassResources::use(device.resources());
}
DeviceScope::~DeviceScope() {
    scoped_device() = previous_;
    exchange_uniform_receiver(previous_ ? previous_->uniforms() : nullptr);
    PassResources::use(previous_ ? previous_->resources() : nullptr);
}
} // namespace Luminumbra::Rendering::Rhi
