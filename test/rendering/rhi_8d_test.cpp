#include "pass_resource_probe.h"
#include "rendering/DiagnosticContributions.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/rhi/DrawResources.h"
#include "rhi_8_fixture.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::DiagnosticScene;

constexpr DiagnosticExtent size{13, 7};
constexpr DiagnosticExtent resized{9, 5};

struct AttachmentFault {
    static inline PFNGLGETINTEGERVPROC get;
    static inline PFNGLCHECKFRAMEBUFFERSTATUSPROC check;
    static inline GLuint failed_target, failed_image;
    static void APIENTRY limited(GLenum key, GLint* value) {
        get(key, value);
        if (key == GL_MAX_DRAW_BUFFERS)
            *value = 6;
    }
    static GLenum APIENTRY incomplete(GLenum binding) {
        failed_target = static_cast<GLuint>(DiagnosticScene::state(GL_DRAW_FRAMEBUFFER_BINDING));
        GLint image = 0;
        glGetFramebufferAttachmentParameteriv(
            binding, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &image);
        failed_image = static_cast<GLuint>(image);
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    }
    enum class Failure {
        Buffers,
        Incomplete
    };
    explicit AttachmentFault(Failure fault) {
        failed_target = failed_image = 0;
        get = glGetIntegerv;
        check = glCheckFramebufferStatus;
        if (fault == Failure::Buffers)
            glGetIntegerv = limited;
        else
            glCheckFramebufferStatus = incomplete;
    }
    ~AttachmentFault() {
        glGetIntegerv = get;
        glCheckFramebufferStatus = check;
    }
};

std::vector<DiagnosticId>
record_ids(DiagnosticScene& scene, const DiagnosticTargets& targets, const std::string& label) {
    const auto [w, h] = targets.extent();
    std::vector<DiagnosticId> pixels(w * h);
    glGetTextureImage(targets.texture(),
                      0,
                      GL_RGBA_INTEGER,
                      GL_UNSIGNED_INT,
                      static_cast<GLsizei>(pixels.size() * sizeof(DiagnosticId)),
                      pixels.data());
    scene.capture.plane(
        label, w, h, "rgba32ui", w * sizeof(DiagnosticId), std::as_bytes(std::span(pixels)));
    return pixels;
}

void record_buffers(DiagnosticScene& scene, const GBuffer& gb, const std::string& label) {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    const auto n = static_cast<unsigned>(DiagnosticScene::state(GL_MAX_DRAW_BUFFERS));
    std::vector<GLint> buffers(n);
    for (unsigned i = 0; i < n; ++i) {
        buffers[i] = DiagnosticScene::state(GL_DRAW_BUFFER0 + i);
        EXPECT_EQ(buffers[i], i == 0 ? GL_COLOR_ATTACHMENT0 : GL_NONE);
    }
    scene.capture.plane(
        label, n, 1, "draw-buffers", n * sizeof(GLint), std::as_bytes(std::span(buffers)));
    std::array<GLboolean, 4> mask{};
    glGetBooleani_v(GL_COLOR_WRITEMASK, 6, mask.data());
    EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE}));
    GLint type = 0;
    glGetFramebufferAttachmentParameteriv(
        GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    EXPECT_EQ(type, GL_NONE);
}

TEST(RhiMigration, IdentityAttachmentRollback) {
    luminumbra_shieldrt::HiddenGlContext context("diagnostic-ids");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid()) << scene.shader->Diagnostic();
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, size.width, size.height);
    ASSERT_NE(RenderProbe::Framebuffer(gb), 0u);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glColorMaski(6, GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    DiagnosticTargets deferred, forward;
    ASSERT_TRUE(deferred.ensure(true, size, 7));
    const auto off = record_ids(scene, deferred, "off");
    EXPECT_TRUE(
        std::ranges::all_of(off, [](const auto& pixel) { return pixel == DiagnosticId{}; }));
    {
        DiagnosticDrawTable table;
        ForwardFeatureSettings settings{};
        settings[0] = true;
        DiagnosticForwardPresence presence(17, 29, size, settings);
        GBufferDiagnosticCapture capture(deferred, table, &forward, &presence);
        {
            GBufferDiagnosticAttachment attachment(gb, size);
            ASSERT_TRUE(capture.deferred_attached());
            auto* variant = capture.variant(scene.shader.get(), true);
            ASSERT_NE(variant, scene.shader.get());
            variant->use();
            capture.write_current({.mesh_path = "models/frame.lmesh",
                                   .shader_variant = "opaque",
                                   .lod = 2,
                                   .provenance = DiagnosticProvenance::Mesh});
            scene.draw(RenderProbe::Framebuffer(gb), size.width, size.height, *variant);
            capture.clear_current_identity();
            scene.draw(RenderProbe::Framebuffer(gb), 2, size.height, *variant);
            auto* zero = capture.variant(scene.shader.get(), false, {}, true);
            ASSERT_NE(zero, scene.shader.get());
            glEnable(GL_SCISSOR_TEST);
            glScissor(2, 0, 1, static_cast<GLsizei>(size.height));
            scene.draw(RenderProbe::Framebuffer(gb), size.width, size.height, *zero);
            glDisable(GL_SCISSOR_TEST);
        }
        ASSERT_TRUE(capture.complete());
        record_buffers(scene, gb, "deferred-buffers");
        const auto ids = record_ids(scene, deferred, "deferred");
        ASSERT_NE(ids, off);
        ASSERT_NE(table.resolve(1), nullptr);
        for (std::size_t i = 0; i < ids.size(); ++i)
            EXPECT_EQ(ids[i], i % size.width < 3 ? DiagnosticId{} : *table.resolve(1));
        {
            std::optional<GBufferDiagnosticAttachment> attachment;
            Rhi::attach_forward(attachment, resources, gb.target, {size.width, size.height});
            auto* variant = capture.variant(scene.shader.get(), false);
            ASSERT_NE(variant, scene.shader.get());
            capture.write(*variant,
                          {.mesh_path = "models/sheet.lmesh",
                           .shader_variant = "water",
                           .pass = DiagnosticPass::Forward,
                           .provenance = DiagnosticProvenance::Mesh});
            scene.draw(RenderProbe::Framebuffer(gb), 5, size.height, *variant);
            glPixelStorei(GL_PACK_SKIP_ROWS, 2);
            glPixelStorei(GL_PACK_SWAP_BYTES, 1);
        }
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_ROWS), 2);
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_SWAP_BYTES), 1);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SWAP_BYTES, 0);
        ASSERT_TRUE(capture.complete());
        record_buffers(scene, gb, "forward-buffers");
        EXPECT_EQ(record_ids(scene, deferred, "retained"), ids);
        const auto contributors = record_ids(scene, forward, "forward");
        ASSERT_NE(table.resolve(2), nullptr);
        for (std::size_t i = 0; i < contributors.size(); ++i)
            EXPECT_EQ(contributors[i], i % size.width < 5 ? *table.resolve(2) : DiagnosticId{});
        const auto water = presence.evidence()[0];
        ASSERT_EQ(water.status, ForwardPresenceStatus::Present);
        EXPECT_EQ(water.visible_draws, 1u);
        EXPECT_EQ(water.contributor_samples, 5u * size.height);
        const std::array<std::uint64_t, 4> counts{water.submitted_draws,
                                                  water.visible_draws,
                                                  water.contributor_samples,
                                                  static_cast<std::uint64_t>(water.status)};
        scene.capture.plane(
            "presence", 4, 1, "u64", sizeof(counts), std::as_bytes(std::span(counts)));
    }
    const auto old = deferred.texture(), old_fbo = deferred.framebuffer();
    {
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(deferred, table);
        const AttachmentFault fault(AttachmentFault::Failure::Buffers);
        EXPECT_FALSE(capture.attach(gb, size)) << "six draw buffers";
        EXPECT_FALSE(capture.complete());
        EXPECT_TRUE(capture.attachment_failed());
    }
    {
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(deferred, table, &forward);
        ASSERT_TRUE(capture.attach(gb, size));
        capture.detach();
        ASSERT_TRUE(capture.complete());
        const AttachmentFault fault(AttachmentFault::Failure::Incomplete);
        EXPECT_FALSE(capture.attach_forward(
            RenderProbe::Framebuffer(gb), RenderProbe::Name(gb, gb.position()), size));
        EXPECT_FALSE(capture.complete()) << "failed forward attach";
        EXPECT_TRUE(capture.attachment_failed());
        EXPECT_EQ(AttachmentFault::failed_target, RenderProbe::Framebuffer(gb));
    }
    record_buffers(scene, gb, "rollback-buffers");
    glBindTextureUnit(3, old);
    ASSERT_FALSE(deferred.ensure(true, resized, 7)) << "bound donor";
    EXPECT_EQ(deferred.texture(), old);
    glBindTextureUnit(3, 0);
    glBindImageTexture(0, old, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32UI);
    ASSERT_FALSE(deferred.ensure(true, resized, 7));
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32UI);
    {
        const AttachmentFault fault(AttachmentFault::Failure::Incomplete);
        ASSERT_FALSE(deferred.ensure(true, resized, 7));
        ASSERT_NE(AttachmentFault::failed_target, 0u);
        ASSERT_NE(AttachmentFault::failed_image, 0u);
        EXPECT_FALSE(glIsFramebuffer(AttachmentFault::failed_target));
        EXPECT_FALSE(glIsTexture(AttachmentFault::failed_image));
        EXPECT_EQ(deferred.texture(), old);
        EXPECT_EQ(deferred.framebuffer(), old_fbo);
        EXPECT_EQ(deferred.extent().width, size.width);
    }
    ASSERT_TRUE(deferred.ensure(true, resized, 7));
    EXPECT_FALSE(glIsFramebuffer(old_fbo));
    EXPECT_FALSE(glIsTexture(old));
    const auto cleared = record_ids(scene, deferred, "resized");
    EXPECT_TRUE(
        std::ranges::all_of(cleared, [](const auto& pixel) { return pixel == DiagnosticId{}; }));
    DestroyGBufferTargets(gb, resources);
    EXPECT_EQ(DiagnosticScene::state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
    scene.capture.finish(scene.draws, 0, "detached/window/mask-1010", glGetError());
}

TEST(RhiMigration, StaleForwardTargetCannotCertifyDeferredIdentity) {
    luminumbra_shieldrt::HiddenGlContext context("stale-forward");
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, size.width, size.height);
    auto live = Rhi::create_dynamic_target(resources, "retired");
    ASSERT_TRUE(live);
    const auto stale = live;
    Rhi::destroy_dynamic_target(resources, live);
    DiagnosticTargets deferred, forward;
    DiagnosticDrawTable table;
    GBufferDiagnosticCapture capture(deferred, table, &forward);
    ASSERT_TRUE(capture.attach(gb, size));
    capture.detach();
    ASSERT_TRUE(capture.complete());
    std::optional<GBufferDiagnosticAttachment> attachment;
    Rhi::attach_forward(attachment, resources, stale, {size.width, size.height});
    EXPECT_FALSE(capture.complete());
    EXPECT_TRUE(capture.attachment_failed());
    EXPECT_EQ(forward.texture(), 0u);
    DestroyGBufferTargets(gb, resources);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
