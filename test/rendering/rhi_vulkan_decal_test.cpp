#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/DecalBoxPass.h"

#include <glm/gtc/matrix_transform.hpp>

namespace {
using namespace VulkanTest;
using Luminumbra::Materials::DecalManifest;
using Luminumbra::Materials::DecalQuality;
constexpr int extent = 64;
constexpr float distance = 5;

struct Stamp {
    std::string receivers = R"(["earth"])";
    double normal = 2, roughness = 0;
    int cell = 64;
};

class VulkanDecals : public VulkanLockstep {
protected:
    void SetUp() override {
        VulkanLockstep::SetUp();
        if (HasFatalFailure() || IsSkipped())
            return;
        image_tolerance = 1.5f / 255;
        context_.set_gbuffer_depth_contract(
            false, glm::perspective(glm::radians(90.f), 1.f, 0.1f, 100.f), glm::vec2(0));
        context_.internal_width = context_.internal_height = extent;
        context_.screen_width = context_.screen_height = extent;
        pass_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass_.init_buffers();
        ASSERT_NO_FATAL_FAILURE(scene(true));
        stamp({});
    }
    void TearDown() override {
        pass_.destroy_buffers();
        pass_.reset_shader();
        if (framebuffer_)
            glDeleteFramebuffers(1, &framebuffer_);
        VulkanLockstep::TearDown();
    }

    // A leaning plane. The top quarter is water, which takes no decals, and the right
    // half is an authored part.
    void scene(bool authored) {
        const glm::vec3 normal(0, std::sin(0.4f), std::cos(0.4f));
        const auto code = glm::vec2(normal) / (normal.y + normal.z) * 0.5f + 0.5f;
        std::vector<float> position, normals, albedo, surface, depth(extent * extent, 0.5f);
        for (int y = 0; y < extent; ++y)
            for (int x = 0; x < extent; ++x) {
                const glm::vec3 ray((static_cast<float>(x) + 0.5f) / extent * 2 - 1,
                                    (static_cast<float>(y) + 0.5f) / extent * 2 - 1,
                                    -1);
                const auto at = ray * (-distance * normal.z / glm::dot(normal, ray));
                const float material = y < extent * 3 / 4 ? 1.f / 255 : 7.f / 255;
                position.insert(position.end(), {at.x, at.y, at.z, 1});
                normals.insert(normals.end(), {code.x, code.y, 0, material});
                albedo.insert(albedo.end(), {0.9f, 0.7f, 0.5f, 0.5f});
                surface.insert(surface.end(), {0, 0, 0, x >= extent / 2 ? 1.f : 0.f});
            }
        gbuffer_ = {};
        gbuffer_.owner = &registry;
        const auto add = [&](std::size_t slot,
                             const char* name,
                             GLenum internal,
                             GLenum format,
                             const std::vector<float>& values) {
            gbuffer_.images[slot] = input(name, extent, extent, internal, format, values);
            return gl_name(gbuffer_.images[slot]);
        };
        if (!framebuffer_)
            glCreateFramebuffers(1, &framebuffer_);
        const std::array colors{add(0, "decal.position", GL_RGBA16F, GL_RGBA, position),
                                add(1, "decal.normal", GL_RGBA8, GL_RGBA, normals),
                                add(2, "decal.albedo", GL_RGBA8, GL_RGBA, albedo)};
        for (GLenum i = 0; i < colors.size(); ++i)
            glNamedFramebufferTexture(framebuffer_, GL_COLOR_ATTACHMENT0 + i, colors[i], 0);
        glNamedFramebufferTexture(
            framebuffer_,
            GL_DEPTH_ATTACHMENT,
            add(5, "decal.depth", GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, depth),
            0);
        if (authored)
            add(6, "decal.authored", GL_RGBA8, GL_RGBA, surface);
        ASSERT_EQ(glCheckNamedFramebufferStatus(framebuffer_, GL_FRAMEBUFFER),
                  GL_FRAMEBUFFER_COMPLETE);
        gbuffer_.target = Resources::import_target(registry, "decal.target", framebuffer_);
    }

    void stamp(const Stamp& stamp) {
        manifest_ = DecalManifest::Parse(
            R"({"schema": "luminumbra.decal_stamps.v1", "summary": "parity",
                "classes": ["earth", "metal"], "atlas": {"cell_px": )" +
            std::to_string(stamp.cell) +
            R"(, "columns": 1}, "stamps": [{"id": "disc", "kind": "splatter",
                "layer": "damage", "size_m": [1.0, 1.0], "depth_m": 0.5,
                "tint": [0.2, 0.1, 0.05], "opacity": 0.8, "angle_fade_deg": [10.0, 75.0],
                "edge_fade": 0.1, "receivers": )" +
            stamp.receivers + R"(, "normal_strength": )" + std::to_string(stamp.normal) +
            R"(, "roughness_delta": )" + std::to_string(stamp.roughness) + R"(}], "rules": []})");
        pass_.configure(manifest_);
    }

    static DecalWorldInstance box(std::uint64_t id, glm::vec2 at = {}, float size = 6) {
        DecalWorldInstance instance;
        instance.id = id;
        instance.box_to_world =
            glm::scale(glm::translate(glm::mat4(1), glm::vec3(at, -distance)), {size, size, 8});
        return instance;
    }

    void run(std::vector<DecalWorldInstance> decals) {
        before_ = gl_values(gbuffer_.albedo());
        before_normal_ = gl_values(gbuffer_.normal());
        pass_.set_instances(std::move(decals));
        lockstep([&] { pass_.execute(context_, gbuffer_, glm::mat4(1)); });
    }

    // The largest change of one channel of an image since before the pass.
    static float
    change(const std::vector<float>& now, const std::vector<float>& before, std::size_t channel) {
        float most = 0;
        for (std::size_t i = channel; i < now.size(); i += 4)
            if (std::abs(now[i] - before[i]) > std::abs(most))
                most = now[i] - before[i];
        return most;
    }
    float albedo_change(std::size_t channel) const {
        return change(gl_values(gbuffer_.albedo()), before_, channel);
    }
    float normal_change(std::size_t channel) const {
        return change(gl_values(gbuffer_.normal()), before_normal_, channel);
    }

    RenderContext context_;
    GBuffer gbuffer_;
    GLuint framebuffer_ = 0;
    DecalManifest manifest_ = DecalManifest::Parse(
        R"({"schema": "luminumbra.decal_stamps.v1", "summary": "none", "classes": ["earth"],
            "atlas": {"cell_px": 64, "columns": 1}, "stamps": [], "rules": []})");
    DecalBoxPass pass_;
    std::vector<float> before_, before_normal_;
};

TEST_F(VulkanDecals, MatchesColorAndNormalAndKeepsMaterialAndRoughness) {
    run({box(1)});
    EXPECT_EQ(decal_draws(), 1u);
    EXPECT_LT(albedo_change(0), -0.2f);
    EXPECT_GT(std::abs(normal_change(0)), 0.02f);
    EXPECT_EQ(albedo_change(3), 0);
    EXPECT_EQ(normal_change(3), 0);
}

TEST_F(VulkanDecals, MatchesRoughnessInBothDirections) {
    stamp({.roughness = 0.25});
    run({box(1)});
    EXPECT_EQ(decal_draws(), 2u);
    EXPECT_GT(albedo_change(3), 0.1f);
    stamp({.roughness = -0.25});
    run({box(1)});
    EXPECT_EQ(decal_draws(), 4u);
    EXPECT_LT(albedo_change(3), -0.1f);
}

TEST_F(VulkanDecals, MatchesAuthoredPartsAndASceneWithoutThem) {
    stamp({.receivers = R"(["metal"])"});
    pass_.set_authored_receiver_mask(manifest_.ClassBit("metal"));
    run({box(1)});
    EXPECT_LT(albedo_change(0), -0.05f) << "the authored part takes the stamp";
    ASSERT_NO_FATAL_FAILURE(scene(false));
    run({box(1)});
    EXPECT_EQ(albedo_change(0), 0) << "nothing is left that takes the stamp";
}

TEST_F(VulkanDecals, MatchesMoreDecalsThanOneBatchHolds) {
    std::vector<DecalWorldInstance> many;
    for (int i = 0; i < 100; ++i)
        many.push_back(box(static_cast<std::uint64_t>(i),
                           {static_cast<float>(i % 10) - 4.5f, static_cast<float>(i / 10) - 4.5f},
                           0.9f));
    pass_.set_quality(DecalQuality::High);
    run(many);
    EXPECT_GT(pass_.stats().drawn, Rhi::kDecalBatchSize);
    EXPECT_EQ(decal_draws(), 2u);
}

TEST_F(VulkanDecals, FollowsANewAtlas) {
    run({box(1)});
    const auto first = gl_values(gbuffer_.albedo());
    ASSERT_NO_FATAL_FAILURE(scene(true));
    stamp({.cell = 16});
    run({box(1)});
    EXPECT_NE(gl_values(gbuffer_.albedo()), first);
}

// OpenGL has no such case: it would draw with a texture name of zero.
TEST_F(VulkanDecals, RefusesASceneItDoesNotKnow) {
    run({box(1)});
    auto missing = gbuffer_;
    missing.images[1] = Resources::import_texture(registry, "decal.unknown", 0);
    const auto refused = draws->draws();
    {
        const Rhi::DeviceScope scope(*draws);
        pass_.execute(context_, missing, glm::mat4(1));
    }
    EXPECT_EQ(draws->draws(), refused);
    EXPECT_EQ(pass_.stats().drawn, 0u);
    EXPECT_NE(draws->last_refusal(), "");
}
} // namespace
