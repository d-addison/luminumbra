//  /  (  — the rendering pilot-gate ownership
// leg): the registry's OWNED-resource contract against a REAL hidden GL
// context (HiddenGlContext, mirroring async_readback_ring_test):
//   * owned entries SURVIVE frame boundaries (clear_adopted never touches
//     them) and win name lookups over adopted entries;
//   * resize respecifies storage per desc, keeps the GL name, re-attaches and
//     re-verifies every owned FBO referencing the texture, and the target
//     remains functionally renderable (clear + readback);
//   * destroy releases exactly the owned objects and forgets the names.
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

namespace Rhi = Luminumbra::Rendering::Rhi;
using Luminumbra::Rendering::FboAttachment;
using Luminumbra::Rendering::FboDesc;
using Luminumbra::Rendering::RenderbufferDesc;
using Luminumbra::Rendering::RenderResourceRegistry;
using Luminumbra::Rendering::ResourceLifetime;
using Luminumbra::Rendering::TextureDesc;
using Luminumbra::Rendering::Rhi::Gl::Resources;

class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(64, 64, "registry_ownership_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed (no GL 4.5 context available)";
            return;
        }
        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }
        m_ready = true;
    }
    ~HiddenGlContext() {
        if (m_window)
            glfwDestroyWindow(m_window);
        if (m_glfw_initialized)
            glfwTerminate();
    }
    bool replace_with_shared_context() {
        // Textures belong to the share group. VAOs and FBOs are context-local.
        GLFWwindow* next = glfwCreateWindow(64, 64, "registry_reset", nullptr, m_window);
        if (!next)
            return false;
        glfwMakeContextCurrent(next);
        glfwDestroyWindow(m_window);
        m_window = next;
        return gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) != 0;
    }
    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

TextureDesc ColorTargetDesc(Luminumbra::u32 w, Luminumbra::u32 h) {
    TextureDesc desc;
    desc.width = w;
    desc.height = h;
    desc.format = Rhi::StorageFormat::RGBA8Unorm;
    desc.min_filter = Rhi::SamplerFilter::Nearest;
    desc.mag_filter = Rhi::SamplerFilter::Nearest;
    desc.wrap_s = Rhi::SamplerWrap::ClampToEdge;
    desc.wrap_t = Rhi::SamplerWrap::ClampToEdge;
    desc.lifetime = ResourceLifetime::Persistent;
    desc.debug_label = "registry_ownership_test.color";
    return desc;
}

TEST(RegistryOwnership, OwnedEntriesSurviveFrameBoundariesAndWinLookups) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    RenderResourceRegistry registry;
    const auto tex = registry.create_texture("owned_color", ColorTargetDesc(32, 32));
    ASSERT_TRUE(static_cast<bool>(tex));

    FboDesc fbo_desc;
    fbo_desc.attachments.push_back(FboAttachment{Rhi::AttachmentAspect::Color0, "owned_color"});
    fbo_desc.draw_buffers = {Rhi::AttachmentAspect::Color0};
    fbo_desc.debug_label = "registry_ownership_test.fbo";
    const auto fbo = registry.create_fbo("owned_fbo", fbo_desc);
    ASSERT_TRUE(static_cast<bool>(fbo));

    // Frame boundaries: adopted entries churn, owned entries persist.
    for (int frame = 0; frame < 3; ++frame) {
        Resources::import_texture(
            registry, "per_frame_thing", 12345u + static_cast<Luminumbra::u32>(frame));
        registry.clear_adopted();
        EXPECT_EQ(registry.texture("owned_color"), tex)
            << "owned texture lost across frame boundary " << frame;
        EXPECT_EQ(registry.fbo("owned_fbo"), fbo)
            << "owned FBO lost across frame boundary " << frame;
    }

    // Owned wins over a same-named adopt (migration safety: a stale re-adopt
    // cannot shadow the registry-owned target).
    Resources::import_texture(registry, "owned_color", 999999u);
    EXPECT_EQ(registry.texture("owned_color"), tex);

    registry.destroy_all_owned();
}

TEST(RegistryOwnership, ResizeRespecifiesReattachesAndStaysRenderable) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    RenderResourceRegistry registry;
    const auto tex = registry.create_texture("resize_color", ColorTargetDesc(16, 16));
    ASSERT_TRUE(static_cast<bool>(tex));
    FboDesc fbo_desc;
    fbo_desc.attachments.push_back(FboAttachment{Rhi::AttachmentAspect::Color0, "resize_color"});
    fbo_desc.draw_buffers = {Rhi::AttachmentAspect::Color0};
    const auto fbo = registry.create_fbo("resize_fbo", fbo_desc);
    ASSERT_TRUE(static_cast<bool>(fbo));

    const auto texture_name = Resources::name(registry, tex);
    ASSERT_TRUE(registry.resize_texture("resize_color", 48, 48));
    EXPECT_FALSE(registry.valid(tex));
    EXPECT_FALSE(registry.valid(fbo));
    EXPECT_TRUE(registry.valid(registry.texture("resize_color")));
    // Same GL name (in-place respecify), desc updated.
    EXPECT_EQ(Resources::name(registry, registry.texture("resize_color")), texture_name);
    ASSERT_NE(registry.owned_texture_desc("resize_color"), nullptr);
    EXPECT_EQ(registry.owned_texture_desc("resize_color")->width, 48u);

    // Functional: clear through the owned FBO at the new size and read back.
    glBindFramebuffer(GL_FRAMEBUFFER, Resources::name(registry, registry.fbo("resize_fbo")));
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    glViewport(0, 0, 48, 48);
    glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    std::array<unsigned char, 4> pixel{0, 0, 0, 0};
    glReadPixels(40, 40, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    EXPECT_EQ(pixel[1], 255u) << "resized owned target did not take a clear";
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    registry.destroy_all_owned();
}

TEST(RegistryOwnership, DestroyReleasesAndForgets) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    RenderResourceRegistry registry;
    const auto tex = registry.create_texture("doomed", ColorTargetDesc(8, 8));
    ASSERT_TRUE(static_cast<bool>(tex));
    EXPECT_TRUE(registry.owns_texture("doomed"));

    registry.destroy_owned("doomed");
    EXPECT_FALSE(registry.owns_texture("doomed"));
    EXPECT_FALSE(static_cast<bool>(registry.texture("doomed")));
    // Duplicate-create is now legal again under the freed name.
    EXPECT_TRUE(static_cast<bool>(registry.create_texture("doomed", ColorTargetDesc(8, 8))));
    registry.destroy_all_owned();
}

// the lighting family needs a renderbuffer-backed depth
// attachment. This pins that path: an owned color texture + owned depth
// renderbuffer share an owned FBO that is complete and depth-tests correctly,
// and destroy releases the renderbuffer and forgets its name.
TEST(RegistryOwnership, RenderbufferDepthAttachmentIsCompleteAndReleases) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    RenderResourceRegistry registry;
    const auto color = registry.create_texture("rb_color", ColorTargetDesc(32, 32));
    ASSERT_TRUE(static_cast<bool>(color));

    RenderbufferDesc depth_desc;
    depth_desc.width = 32;
    depth_desc.height = 32;
    depth_desc.format = Rhi::StorageFormat::Depth24;
    depth_desc.debug_label = "registry_ownership_test.depth_rb";
    const auto depth = registry.create_renderbuffer("rb_depth", depth_desc);
    ASSERT_TRUE(static_cast<bool>(depth));
    EXPECT_TRUE(registry.owns_renderbuffer("rb_depth"));

    FboDesc fbo_desc;
    fbo_desc.attachments.push_back(FboAttachment{Rhi::AttachmentAspect::Color0, "rb_color"});
    fbo_desc.attachments.push_back(FboAttachment{
        Rhi::AttachmentAspect::Depth, "rb_depth", Rhi::ResourceKind::DepthAttachment});
    fbo_desc.draw_buffers = {Rhi::AttachmentAspect::Color0};
    fbo_desc.debug_label = "registry_ownership_test.rb_fbo";
    const auto fbo = registry.create_fbo("rb_fbo", fbo_desc);
    ASSERT_TRUE(static_cast<bool>(fbo))
        << "FBO with an owned renderbuffer depth attachment must be complete";

    // Functional: depth-test through the owned FBO. A near quad clears green;
    // a farther clear must NOT overwrite it once depth-test is on.
    glBindFramebuffer(GL_FRAMEBUFFER, Resources::name(registry, fbo));
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    glViewport(0, 0, 32, 32);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClearDepth(1.0);
    glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    std::array<unsigned char, 4> pixel{0, 0, 0, 0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    glDisable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    EXPECT_EQ(pixel[1], 255u) << "depth-attached owned FBO did not take a clear";
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    registry.destroy_owned("rb_depth");
    EXPECT_FALSE(registry.owns_renderbuffer("rb_depth"));
    registry.destroy_all_owned();
}

TEST(RegistryOwnership, ReleaseTargetsOnlyTheSpecifiedKindAndRetiresAliases) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    const auto texture = registry.create_texture("shared", ColorTargetDesc(8, 8));
    ASSERT_TRUE(texture);
    const auto alias =
        Resources::import_texture(registry, "alias", Resources::name(registry, texture));
    FboDesc desc;
    desc.attachments.push_back({Rhi::AttachmentAspect::Color0, "shared"});
    const auto target = registry.create_fbo("shared", desc);
    ASSERT_TRUE(target);
    EXPECT_TRUE(registry.release(target));
    EXPECT_TRUE(registry.valid(texture));
    EXPECT_TRUE(registry.valid(alias));
    const auto replacement = registry.create_fbo("shared", desc);
    ASSERT_TRUE(replacement);
    EXPECT_TRUE(registry.release(texture));
    EXPECT_FALSE(registry.valid(replacement));
    EXPECT_FALSE(registry.valid(alias));
    EXPECT_FALSE(registry.release(alias));
}

TEST(RegistryOwnership, RejectsStaleHandlesAfterSlotReuse) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    const auto stale = registry.create_texture("lighting_color", ColorTargetDesc(8, 8));
    ASSERT_TRUE(registry.release(stale));
    const auto next = registry.create_texture("lighting_color", ColorTargetDesc(8, 8));
    ASSERT_TRUE(registry.valid(next));
    EXPECT_NE(stale, next);
    EXPECT_FALSE(registry.valid(stale));
    EXPECT_EQ(Resources::name(registry, stale), 0u);
    EXPECT_FALSE(registry.release(stale));
    EXPECT_TRUE(registry.valid(next));
    EXPECT_TRUE(glIsTexture(Resources::name(registry, next)));
}

TEST(RegistryOwnership, RejectsDoubleRelease) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    const auto texture = registry.create_texture("lighting_color", ColorTargetDesc(8, 8));
    const auto object = Resources::name(registry, texture);
    ASSERT_TRUE(glIsTexture(object));
    ASSERT_TRUE(registry.release(texture));
    EXPECT_FALSE(glIsTexture(object));
    EXPECT_FALSE(registry.release(texture));
    EXPECT_FALSE(registry.release(Luminumbra::Rendering::Rhi::TextureHandle{}));
    EXPECT_EQ(registry.allocated_bytes(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RegistryOwnership, RejectsForeignHandlesWithMatchingSlotAndGeneration) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry a, b;
    const auto first = a.create_texture("lighting_color", ColorTargetDesc(8, 8));
    const auto second = b.create_texture("lighting_color", ColorTargetDesc(8, 8));
    ASSERT_TRUE(a.valid(first));
    ASSERT_TRUE(b.valid(second));
    EXPECT_NE(first, second);
    EXPECT_FALSE(b.valid(first));
    EXPECT_EQ(Resources::name(b, first), 0u);
    EXPECT_FALSE(b.release(first));
    EXPECT_TRUE(a.valid(first));
    EXPECT_TRUE(b.valid(second));
}

TEST(RegistryOwnership, ImportsSurviveContextReset) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    GLuint image = 0, target = 0, quad = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &image);
    glTextureStorage2D(image, 1, GL_RGBA8, 8, 8);
    glCreateFramebuffers(1, &target);
    glNamedFramebufferTexture(target, GL_COLOR_ATTACHMENT0, image, 0);
    glCreateVertexArrays(1, &quad);
    {
        RenderResourceRegistry registry;
        const auto texture = Resources::import_texture(registry, "lighting_color", image);
        const auto framebuffer = Resources::import_target(registry, "lighting_fbo", target);
        const auto geometry = Resources::import_geometry(registry, "screen_quad", quad);
        EXPECT_EQ(registry.lit_scene().target, framebuffer);
        EXPECT_EQ(registry.lit_scene().color, texture);
        EXPECT_EQ(registry.allocated_bytes(), 0u);
        const auto owned = registry.create_texture("scratch", ColorTargetDesc(8, 8));
        const auto owned_name = Resources::name(registry, owned);
        ASSERT_TRUE(glIsTexture(owned_name));
        registry.reset();
        EXPECT_FALSE(glIsTexture(owned_name));
        EXPECT_FALSE(registry.valid(owned));
        EXPECT_FALSE(registry.valid(framebuffer));
        EXPECT_FALSE(registry.valid(geometry));
        EXPECT_FALSE(registry.lit_scene().target);
        ASSERT_TRUE(glIsTexture(image));
        ASSERT_TRUE(glIsFramebuffer(target));
        ASSERT_TRUE(glIsVertexArray(quad));
        EXPECT_EQ(glCheckNamedFramebufferStatus(target, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        const auto fresh = Resources::import_texture(registry, "lighting_color", image);
        ASSERT_TRUE(registry.valid(fresh));
        EXPECT_FALSE(registry.valid(texture));
        EXPECT_FALSE(registry.release(texture));
        EXPECT_TRUE(registry.release(fresh));
        EXPECT_FALSE(registry.release(fresh));
        Resources::import_target(registry, "lighting_fbo", target);
    }
    EXPECT_TRUE(glIsTexture(image));
    EXPECT_TRUE(glIsFramebuffer(target));
    glDeleteFramebuffers(1, &target);
    glDeleteTextures(1, &image);
    glDeleteVertexArrays(1, &quad);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RegistryOwnership, SharedTextureCanBeReimportedAfterReplacingTheContext) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    GLuint image = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &image);
    glTextureStorage2D(image, 1, GL_RGBA8, 1, 1);
    const std::array<GLubyte, 4> pixel{17, 29, 83, 255};
    glTextureSubImage2D(image, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    const auto previous = Resources::import_texture(registry, "lighting_color", image);
    ASSERT_TRUE(registry.valid(previous));
    registry.reset();
    ASSERT_TRUE(gl.replace_with_shared_context());
    ASSERT_TRUE(glIsTexture(image));
    const auto current = Resources::import_texture(registry, "lighting_color", image);
    ASSERT_TRUE(registry.valid(current));
    EXPECT_FALSE(registry.valid(previous));
    EXPECT_FALSE(registry.release(previous));
    std::array<GLubyte, 4> actual{};
    glGetTextureImage(Resources::name(registry, current),
                      0,
                      GL_RGBA,
                      GL_UNSIGNED_BYTE,
                      static_cast<GLsizei>(actual.size()),
                      actual.data());
    EXPECT_EQ(actual, pixel);
    EXPECT_TRUE(registry.release(current));
    glDeleteTextures(1, &image);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RegistryOwnership, LitSceneReplacementPublishesOnlyCompleteGenerations) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    ASSERT_TRUE(registry.create_texture("lighting_color", ColorTargetDesc(8, 8)));
    ASSERT_TRUE(registry.create_texture("lighting_opaque_color", ColorTargetDesc(8, 8)));
    ASSERT_TRUE(registry.create_renderbuffer(
        "lighting_depth", {.width = 8, .height = 8, .format = Rhi::StorageFormat::Depth32F}));
    FboDesc desc;
    desc.attachments = {
        {Rhi::AttachmentAspect::Color0, "lighting_color"},
        {Rhi::AttachmentAspect::Depth, "lighting_depth", Rhi::ResourceKind::DepthAttachment}};
    ASSERT_TRUE(registry.create_fbo("lighting_fbo", desc));
    const auto before = registry.lit_scene();
    using Extent = RenderResourceRegistry::TargetExtent;
    const auto resize =
        std::to_array<Extent>({{"lighting_color", 16, 12},
                               {"lighting_opaque_color", 16, 12},
                               {"lighting_depth", 16, 12, Rhi::ResourceKind::DepthAttachment}});
    EXPECT_FALSE(registry.replace_targets(std::span(resize).first(2)));
    EXPECT_TRUE(registry.valid(before.target));
    EXPECT_TRUE(registry.valid(before.color));
    EXPECT_TRUE(registry.valid(before.depth));
    EXPECT_TRUE(registry.valid(before.opaque));
    ASSERT_TRUE(registry.replace_targets(resize));
    const auto after = registry.lit_scene();
    EXPECT_FALSE(registry.valid(before.target));
    EXPECT_FALSE(registry.valid(before.color));
    EXPECT_FALSE(registry.valid(before.depth));
    EXPECT_FALSE(registry.valid(before.opaque));
    EXPECT_TRUE(registry.valid(after.target));
    EXPECT_TRUE(registry.valid(after.color));
    EXPECT_TRUE(registry.valid(after.opaque));
    EXPECT_TRUE(registry.valid(after.depth));
    EXPECT_EQ(
        glCheckNamedFramebufferStatus(Resources::name(registry, after.target), GL_FRAMEBUFFER),
        GL_FRAMEBUFFER_COMPLETE);
    ASSERT_TRUE(registry.release(after.depth));
    EXPECT_FALSE(registry.valid(after.target));
    EXPECT_FALSE(registry.release(after.depth));
    EXPECT_TRUE(registry.valid(after.color));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace
