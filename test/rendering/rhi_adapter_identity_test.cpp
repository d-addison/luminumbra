#include "../performance/shieldrt_gl_harness.h"
#include "core/HardwareInfo.h"

#include <gtest/gtest.h>
#include <utility>

namespace {

struct FailedAdapterQuery {
    static inline PFNGLGETSTRINGPROC original = nullptr;

    static const GLubyte* APIENTRY query(GLenum name) {
        if (name == GL_VENDOR)
            return nullptr;
        if (name == GL_RENDERER)
            (void)original(GL_NONE); // Fail the probe despite the subsequent valid string.
        return original(name);
    }

    FailedAdapterQuery() {
        original = std::exchange(glGetString, query);
    }
    ~FailedAdapterQuery() {
        glGetString = original;
    }
};

TEST(RhiMigration, AdapterIdentityUnavailable) {
    using Luminumbra::Client::DetectHardwareInfo;
    using luminumbra_shieldrt::GlString;
    luminumbra_shieldrt::HiddenGlContext context("Adapter identity");
    if (!context.ready())
        GTEST_SKIP() << context.error();

    auto* window = glfwGetCurrentContext();
    ASSERT_NE(window, nullptr);
    const auto vendor = GlString(GL_VENDOR);
    const auto renderer = GlString(GL_RENDERER);
    const auto version = GlString(GL_VERSION);
    ASSERT_FALSE(vendor.empty());
    ASSERT_FALSE(renderer.empty());
    ASSERT_FALSE(version.empty());
    int width = 0, height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    {
        const FailedAdapterQuery failure;
        const auto unavailable = DetectHardwareInfo(window);
        EXPECT_TRUE(unavailable.inputs.vendor.empty());
        EXPECT_TRUE(unavailable.inputs.renderer.empty());
        EXPECT_EQ(unavailable.inputs.version, version);
        EXPECT_EQ(unavailable.recommendation.reason.identityRule,
                  luminumbra::core::GraphicsIdentityRule::MissingIdentity);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    (void)glGetString(GL_NONE); // Leave a stale error for the next detection.
    const auto recovered = DetectHardwareInfo(window);
    EXPECT_EQ(recovered.inputs.vendor, vendor);
    EXPECT_EQ(recovered.inputs.renderer, renderer);
    EXPECT_EQ(recovered.inputs.version, version);
    EXPECT_EQ(recovered.inputs.framebufferWidth, width);
    EXPECT_EQ(recovered.inputs.framebufferHeight, height);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace
