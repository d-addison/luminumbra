#include "../FrameStages.h"
#include "../../FarWorldReplay.h"
#include "../../GBuffer.h"
#include "../../RenderContext.h"
#include "../DrawResources.h"
#include "../PassResources.h"
#include "Resources.h"
#include "core/Log.h"

#include <array>
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::FrameStages {
namespace {
constexpr auto kSurfaceOutputs = std::to_array<GLenum>({GL_COLOR_ATTACHMENT0,
                                                        GL_COLOR_ATTACHMENT1,
                                                        GL_COLOR_ATTACHMENT2,
                                                        GL_COLOR_ATTACHMENT3,
                                                        GL_NONE,
                                                        GL_COLOR_ATTACHMENT5});

TargetHandle presentation_target(RenderResourceRegistry& registry, u32 framebuffer) {
    // Retire the last import even if the new offscreen request is invalid.
    const auto live = framebuffer && glIsFramebuffer(framebuffer) ? framebuffer : 0u;
    return Gl::Resources::import_target(registry, "presentation", live);
}

void viewport(Extent extent) {
    glViewport(0, 0, static_cast<GLsizei>(extent.width), static_cast<GLsizei>(extent.height));
}

bool bind_surface(const RenderResourceRegistry& registry, const GBuffer& buffer) {
    const auto target = Gl::Resources::name(registry, buffer.target);
    if (!target || buffer.target != registry.fbo("gbuffer_fbo"))
        return false;
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, target);
    return true;
}
// Each draw of a device without OpenGL brings its whole state, so a stage only checks its target.
bool holds(const RenderResourceRegistry& registry, const GBuffer& buffer) {
    return buffer.target && buffer.target == registry.fbo("gbuffer_fbo");
}
} // namespace

void startup() {
    if (without_opengl())
        return;
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glClearDepth(0.0);
    glDepthFunc(GL_GREATER);
}

void begin_frame() {
    if (without_opengl())
        return;
    glBindVertexArray(0);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    // Wireframe is a depth-tested overlay on the shaded scene.
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
}

void finish_shadow(Extent scene) {
    if (without_opengl())
        return;
    viewport(scene);
}

bool begin_plants(const RenderResourceRegistry& registry, const GBuffer& buffer, Extent scene) {
    if (without_opengl())
        return holds(registry, buffer);
    if (!bind_surface(registry, buffer))
        return false;
    // Leave motion untouched. Occlude authored emission when that plane exists.
    glDrawBuffers(buffer.authored() ? 6 : 4, kSurfaceOutputs.data());
    viewport(scene);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);
    return true;
}

void finish_gbuffer() {
    if (without_opengl())
        return;
    glBindVertexArray(0);
    glDisable(GL_CULL_FACE);
}

bool begin_decals(const RenderResourceRegistry& registry, const GBuffer& buffer, Extent scene) {
    if (without_opengl())
        return holds(registry, buffer);
    if (!bind_surface(registry, buffer))
        return false;
    glDrawBuffer(GL_COLOR_ATTACHMENT2);
    viewport(scene);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    return true;
}

void decal_blend(bool traces) {
    if (without_opengl())
        return;
    glBlendFuncSeparate(GL_SRC_ALPHA,
                        traces ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE,
                        traces ? GL_ZERO : GL_SRC_ALPHA,
                        GL_ONE);
}

void finish_decals() {
    if (without_opengl())
        return;
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glDrawBuffers(4, kSurfaceOutputs.data());
    release_target();
}

void begin_lighting() {
    if (without_opengl())
        return;
    glEnable(GL_CULL_FACE);
}

bool begin_water(const RenderResourceRegistry& registry, TargetHandle lighting) {
    if (without_opengl())
        return registry.valid(lighting);
    const auto target = Gl::Resources::name(registry, lighting);
    if (!target)
        return false;
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    return true;
}

void clear_occlusion(const RenderResourceRegistry& registry, TargetHandle occlusion) {
    const auto image = registry.texture("ssao_blur");
    if (auto* other = PassResources::owner(image)) {
        if (!registry.valid(occlusion) || !other->clear(image, 1.0f))
            LUMINUMBRA_CORE_ERROR("The occlusion image could not be cleared");
        return;
    }
    const auto target = Gl::Resources::name(registry, occlusion);
    if (!target)
        return;
    constexpr GLfloat white[4]{1.0f, 1.0f, 1.0f, 1.0f};
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glClearBufferfv(GL_COLOR, 0, white);
}

void finish_geometry() {
    if (without_opengl())
        return;
    glBindVertexArray(0);
}

void release_target() {
    if (without_opengl())
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

CloudTarget create_cloud(RenderResourceRegistry& registry, Extent extent, int scale) {
    const auto color = create_color(registry,
                                    "cloud_halfres",
                                    extent,
                                    ColorFormat::RGBA16,
                                    Sampling::LinearClamp,
                                    "cloud_halfres.color");
    if (!color)
        return {};
    const auto target =
        create_color_target(registry, "cloud_halfres", "cloud_halfres", "cloud_halfres.fbo");
    if (!target) {
        (void)registry.release(color);
        return {};
    }
    return {target, color, extent, scale};
}

void destroy_cloud(RenderResourceRegistry& registry, CloudTarget& cloud) {
    // Releasing the image also retires its dependent framebuffer.
    if (cloud.color)
        (void)registry.release(cloud.color);
    cloud = {};
}

u32 OffscreenTarget::framebuffer() const {
    if (!preview)
        return external;
    const auto resources = owner.lock();
    return resources ? Gl::Resources::name(*resources, preview) : 0;
}

bool prepare_output(RenderContext& ctx, const OffscreenTarget* redirect) {
    if (!ctx.registry)
        return false;
    ctx.offscreen_active = redirect != nullptr;
    ctx.preview_source = redirect ? redirect->preview : TargetHandle{};
    ctx.preview_owner = redirect ? redirect->owner : std::weak_ptr<const RenderResourceRegistry>{};
    ctx.offscreen_w = redirect ? redirect->extent.width : 0;
    ctx.offscreen_h = redirect ? redirect->extent.height : 0;
    if (without_opengl())
        // The device knows the target of a preview by its handle. A name from outside is
        // OpenGL's, so it leaves the handle empty and the check below refuses it.
        ctx.presentation = ctx.preview_source;
    else
        ctx.presentation =
            presentation_target(*ctx.registry, redirect ? redirect->framebuffer() : 0);
    return !redirect || (ctx.presentation && ctx.offscreen_w && ctx.offscreen_h);
}

bool begin_debug_view(const RenderContext& ctx) {
    if (!ctx.presentation_valid())
        return false;
    if (without_opengl())
        return true;
    const auto target = Gl::Resources::name(*ctx.registry, ctx.presentation);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
    viewport({ctx.dest_width(), ctx.dest_height()});
    return true;
}

void clear_output(RenderResourceRegistry& registry) {
    if (without_opengl())
        return;
    (void)presentation_target(registry, 0);
}

std::size_t drain_errors() {
    if (without_opengl())
        return 0;
    std::size_t count = 0;
    while (count < kErrorLimit && glGetError() != GL_NO_ERROR)
        ++count;
    return count;
}
} // namespace Luminumbra::Rendering::Rhi::FrameStages
