// Box decal scene tests on a hidden GL 4.5 context. A synthetic G-buffer (a plane facing the
// camera, optionally tilted) is decaled by the real DecalBoxPass with the real shaders, then the
// attachments are read back. Each case pins one acceptance property of docs/decals.md: receiver
// opt-in, angle fade, normal reorientation, roughness delta, byte-identity without decals and the
// per-frame cap. The cases hold counts and pixel values only; none of them measures time.
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/DecalBoxPass.h"
#include "pass_resource_probe.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::Materials::DecalManifest;
using Luminumbra::Materials::DecalQuality;

constexpr std::uint32_t kSize = 64;
constexpr float kPlaneDistance = 5.0f;
constexpr std::uint8_t kEarthMaterial = 1;
constexpr std::uint8_t kWaterMaterial = 7;
constexpr std::uint8_t kBackgroundAlbedo = 230;
constexpr std::uint8_t kBackgroundRoughness = 128;

struct PlaneScene {
    float tilt_deg = 0.0f; // Rotation of the receiver about X; 0 faces the camera.
    std::uint8_t material = kEarthMaterial;
    bool authored = false;
};

struct Readback {
    std::vector<std::uint8_t> normal;
    std::vector<std::uint8_t> albedo;
    bool operator==(const Readback& other) const {
        return normal == other.normal && albedo == other.albedo;
    }
};

std::string ManifestJson(const std::string& receivers,
                         double normal_strength,
                         double roughness_delta,
                         const std::string& angle_fade = "[40.0, 75.0]") {
    return std::string(R"({"schema": "luminumbra.decal_stamps.v1", "summary": "scene test",
  "classes": ["earth", "metal"], "atlas": {"cell_px": 64, "columns": 1},
  "stamps": [{"id": "disc", "kind": "splatter", "layer": "damage", "receivers": )") +
           receivers + R"(, "size_m": [1.0, 1.0], "depth_m": 0.5, "tint": [0.2, 0.1, 0.05],
    "opacity": 1.0, "normal_strength": )" +
           std::to_string(normal_strength) + R"(, "roughness_delta": )" +
           std::to_string(roughness_delta) + R"(, "angle_fade_deg": )" + angle_fade +
           R"(, "edge_fade": 0.1}],
  "rules": []})";
}

glm::vec3 DecodeOct(float x, float y) {
    glm::vec2 e(x * 2.0f - 1.0f, y * 2.0f - 1.0f);
    glm::vec3 v(e.x, e.y, 1.0f - std::fabs(e.x) - std::fabs(e.y));
    if (v.z < 0.0f) {
        const glm::vec2 w = (glm::vec2(1.0f) - glm::abs(glm::vec2(v.y, v.x)));
        v.x = w.x * (v.x >= 0.0f ? 1.0f : -1.0f);
        v.y = w.y * (v.y >= 0.0f ? 1.0f : -1.0f);
    }
    return glm::normalize(v);
}

glm::vec2 EncodeOct(glm::vec3 n) {
    n /= (std::fabs(n.x) + std::fabs(n.y) + std::fabs(n.z));
    glm::vec2 e(n.x, n.y);
    if (n.z < 0.0f) {
        e = (glm::vec2(1.0f) - glm::abs(glm::vec2(n.y, n.x)));
        e.x *= n.x >= 0.0f ? 1.0f : -1.0f;
        e.y *= n.y >= 0.0f ? 1.0f : -1.0f;
    }
    return e * 0.5f + 0.5f;
}

TEST(DecalStory, RetainedChannelsWeightProjectedStampsInLayerOrder) {
    using Luminumbra::Props::StoryState;
    const auto manifest = DecalManifest::LoadFile(LUMINUMBRA_SOURCE_ROOT
                                                  "/test/fixtures/world_content/story_stamps.json");
    const glm::mat4 identity(1.f);
    std::vector<DecalWorldInstance> boxes;
    AppendPartDecals(boxes, manifest, "panel", 12, {}, identity, 1);
    EXPECT_TRUE(boxes.empty());
    const StoryState story{.burn = 51, .damage = 204, .flags = StoryState::repaired};
    AppendPartDecals(boxes, manifest, "panel", 12, {}, identity, 1, story);
    ASSERT_EQ(boxes.size(), 3u);
    const std::array order{0u, 2u, 1u};
    const std::array weights{.8f, .2f, .8f};
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        ASSERT_EQ(boxes[i].stamp_index, order[i]);
        const auto gpu = MakeDecalBoxInstance(manifest, boxes[i], identity);
        EXPECT_FLOAT_EQ(gpu.tint_opacity[3], manifest.Stamps()[order[i]].opacity * weights[i]);
    }
    boxes.clear();
    AppendPartDecals(boxes, manifest, "panel", 12, {}, identity, 1, {.burn = 255});
    ASSERT_EQ(boxes.size(), 1u);
    EXPECT_EQ(boxes.front().stamp_index, 2u);
}

class DecalBoxScene : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(glfwInit());
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        glfwWindowHint(GLFW_OPENGL_DEBUG_CONTEXT, GLFW_TRUE);
        window = glfwCreateWindow(16, 16, "decal scene", nullptr, nullptr);
        ASSERT_NE(window, nullptr) << "OpenGL 4.5 is required; this test must not skip";
        glfwMakeContextCurrent(window);
        ASSERT_TRUE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)));
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(
            [](GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar* message, const void*) {
                if (type == GL_DEBUG_TYPE_ERROR)
                    ADD_FAILURE() << "GL debug error: " << message;
            },
            nullptr);
        MakeGBuffer();
        projection = glm::perspective(glm::radians(90.0f), 1.0f, 0.1f, 100.0f);
        ctx.set_gbuffer_depth_contract(false, projection, glm::vec2(0.0f));
        ctx.internal_width = kSize;
        ctx.internal_height = kSize;
        ctx.screen_width = kSize;
        ctx.screen_height = kSize;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_buffers();
    }

    void TearDown() override {
        pass.destroy_buffers();
        pass.reset_shader();
        if (framebuffer != 0) {
            glDeleteFramebuffers(1, &framebuffer);
            const std::array<GLuint, 5> textures = {RenderProbe::Name(gbuffer, gbuffer.position()),
                                                    RenderProbe::Name(gbuffer, gbuffer.normal()),
                                                    RenderProbe::Name(gbuffer, gbuffer.albedo()),
                                                    RenderProbe::DepthImage(gbuffer),
                                                    RenderProbe::Name(gbuffer, gbuffer.authored())};
            glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
        }
        if (window)
            glfwDestroyWindow(window);
        glfwTerminate();
    }

    static GLuint MakeTexture(GLenum format) {
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, kSize, kSize);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return id;
    }

    void MakeGBuffer() {
        gbuffer.owner = &fixture_resources;
        gbuffer.images[0] = RenderProbe::Resources::import_texture(
            fixture_resources, "position", MakeTexture(GL_RGBA16F));
        gbuffer.images[1] = RenderProbe::Resources::import_texture(
            fixture_resources, "normal", MakeTexture(GL_RGBA8));
        gbuffer.images[2] = RenderProbe::Resources::import_texture(
            fixture_resources, "albedo", MakeTexture(GL_RGBA8));
        gbuffer.images[5] = RenderProbe::Resources::import_texture(
            fixture_resources, "depth", MakeTexture(GL_DEPTH_COMPONENT32F));
        gbuffer.images[6] = RenderProbe::Resources::import_texture(
            fixture_resources, "authored", MakeTexture(GL_RGBA8));
        glGenFramebuffers(1, &framebuffer);
        gbuffer.target =
            RenderProbe::Resources::import_target(fixture_resources, "decal", framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D,
                               RenderProbe::Name(gbuffer, gbuffer.position()),
                               0);
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT1,
                               GL_TEXTURE_2D,
                               RenderProbe::Name(gbuffer, gbuffer.normal()),
                               0);
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT2,
                               GL_TEXTURE_2D,
                               RenderProbe::Name(gbuffer, gbuffer.albedo()),
                               0);
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_DEPTH_ATTACHMENT,
                               GL_TEXTURE_2D,
                               RenderProbe::DepthImage(gbuffer),
                               0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    // The receiver plane through (0, 0, -kPlaneDistance), seen by a camera at the origin looking
    // down -Z with a 90 degree frustum, so pixel (i, j) maps to ndc by the usual centre rule.
    void Upload(const PlaneScene& scene) {
        const float tilt = glm::radians(scene.tilt_deg);
        receiver_normal = glm::vec3(0.0f, std::sin(tilt), std::cos(tilt));
        const glm::vec3 plane_point(0.0f, 0.0f, -kPlaneDistance);
        std::vector<float> positions(kSize * kSize * 4, 0.0f);
        std::vector<std::uint8_t> normals(kSize * kSize * 4);
        std::vector<std::uint8_t> albedo(kSize * kSize * 4);
        std::vector<std::uint8_t> authored(kSize * kSize * 4, 0);
        std::vector<float> depth(kSize * kSize, 0.5f);
        const glm::vec2 oct = EncodeOct(receiver_normal);
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const std::size_t i = y * kSize + x;
                const float ndc_x = (static_cast<float>(x) + 0.5f) / kSize * 2.0f - 1.0f;
                const float ndc_y = (static_cast<float>(y) + 0.5f) / kSize * 2.0f - 1.0f;
                const glm::vec3 dir(ndc_x, ndc_y, -1.0f);
                const float t =
                    glm::dot(receiver_normal, plane_point) / glm::dot(receiver_normal, dir);
                const glm::vec3 position = dir * t;
                positions[i * 4 + 0] = position.x;
                positions[i * 4 + 1] = position.y;
                positions[i * 4 + 2] = position.z;
                positions[i * 4 + 3] = 1.0f;
                normals[i * 4 + 0] = static_cast<std::uint8_t>(std::lround(oct.x * 255.0f));
                normals[i * 4 + 1] = static_cast<std::uint8_t>(std::lround(oct.y * 255.0f));
                normals[i * 4 + 2] = 0;
                normals[i * 4 + 3] = scene.material;
                albedo[i * 4 + 0] = albedo[i * 4 + 1] = albedo[i * 4 + 2] = kBackgroundAlbedo;
                albedo[i * 4 + 3] = kBackgroundRoughness;
                authored[i * 4 + 3] = scene.authored ? 255 : 0;
            }
        }
        const auto put = [](GLuint texture, GLenum format, GLenum type, const void* data) {
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kSize, kSize, format, type, data);
        };
        put(RenderProbe::Name(gbuffer, gbuffer.position()), GL_RGBA, GL_FLOAT, positions.data());
        put(RenderProbe::Name(gbuffer, gbuffer.normal()),
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            normals.data());
        put(RenderProbe::Name(gbuffer, gbuffer.albedo()), GL_RGBA, GL_UNSIGNED_BYTE, albedo.data());
        put(RenderProbe::Name(gbuffer, gbuffer.authored()),
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            authored.data());
        put(RenderProbe::DepthImage(gbuffer), GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        before = Read();
    }

    Readback Read() const {
        Readback out;
        out.normal.resize(kSize * kSize * 4);
        out.albedo.resize(kSize * kSize * 4);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_UNSIGNED_BYTE, out.normal.data());
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_UNSIGNED_BYTE, out.albedo.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return out;
    }

    void Configure(const std::string& json) {
        manifest = DecalManifest::Parse(json);
        pass.configure(manifest);
    }

    // One box centred on the receiver plane: 6 m across and 8 m deep, projecting along +Z.
    static DecalWorldInstance Box(std::uint64_t id) {
        DecalWorldInstance instance;
        instance.id = id;
        instance.stamp_index = 0;
        instance.box_to_world =
            glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, -kPlaneDistance)) *
            glm::scale(glm::mat4(1.0f), glm::vec3(6.0f, 6.0f, 8.0f));
        return instance;
    }

    Readback Run(std::vector<DecalWorldInstance> instances) {
        pass.set_instances(std::move(instances));
        pass.execute(ctx, gbuffer, glm::mat4(1.0f));
        return Read();
    }

    static std::size_t Index(std::uint32_t x, std::uint32_t y) {
        return (static_cast<std::size_t>(y) * kSize + x) * 4;
    }

    // Sum of the absolute albedo rgb change at a pixel.
    int AlbedoDelta(const Readback& after, std::uint32_t x, std::uint32_t y) const {
        int total = 0;
        for (std::size_t c = 0; c < 3; ++c)
            total += std::abs(static_cast<int>(after.albedo[Index(x, y) + c]) -
                              static_cast<int>(before.albedo[Index(x, y) + c]));
        return total;
    }

    int TotalAlbedoDelta(const Readback& after) const {
        int total = 0;
        for (std::uint32_t y = 0; y < kSize; ++y)
            for (std::uint32_t x = 0; x < kSize; ++x)
                total += AlbedoDelta(after, x, y);
        return total;
    }

    static float NormalAngleDeg(const std::vector<std::uint8_t>& a,
                                const std::vector<std::uint8_t>& b,
                                std::size_t index) {
        const glm::vec3 na = DecodeOct(a[index] / 255.0f, a[index + 1] / 255.0f);
        const glm::vec3 nb = DecodeOct(b[index] / 255.0f, b[index + 1] / 255.0f);
        return glm::degrees(std::acos(std::clamp(glm::dot(na, nb), -1.0f, 1.0f)));
    }

    GLFWwindow* window = nullptr;
    GBuffer gbuffer;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    GLuint framebuffer = 0;
    glm::mat4 projection{1.0f};
    RenderContext ctx;
    DecalBoxPass pass;
    DecalManifest manifest = DecalManifest::Parse(ManifestJson(R"(["earth"])", 1.0, 0.0));
    glm::vec3 receiver_normal{0.0f, 0.0f, 1.0f};
    Readback before;
};

constexpr std::uint32_t kCentre = kSize / 2;

TEST_F(DecalBoxScene, DecalOnEarthReceiverWritesAlbedoInsideTheBoxOnly) {
    Upload({});
    Configure(ManifestJson(R"(["earth"])", 1.0, 0.0));
    const auto after = Run({Box(1)});
    EXPECT_GE(pass.stats().draw_calls, 1u);
    EXPECT_EQ(pass.stats().drawn, 1u);
    // The stamp centre is solid: albedo moves to the stamp colour (tint 0.2, 0.1, 0.05).
    EXPECT_GT(AlbedoDelta(after, kCentre, kCentre), 60);
    EXPECT_LT(after.albedo[Index(kCentre, kCentre)], kBackgroundAlbedo);
    // Pixels outside the 6 m box (x beyond +-3 m at 5 m depth) are byte-identical.
    for (std::uint32_t y = 0; y < kSize; ++y) {
        EXPECT_EQ(AlbedoDelta(after, 0, y), 0);
        EXPECT_EQ(AlbedoDelta(after, kSize - 1, y), 0);
    }
    // Alpha channels (roughness, material id) stay untouched with a zero roughness delta.
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) {
        EXPECT_EQ(after.albedo[i * 4 + 3], before.albedo[i * 4 + 3]);
        EXPECT_EQ(after.normal[i * 4 + 3], before.normal[i * 4 + 3]);
    }
}

TEST_F(DecalBoxScene, MaskedOutReceiverMaterialIsUntouched) {
    // Water carries material id 7, which has no receiver class; the box overlaps it fully.
    Upload({.material = kWaterMaterial});
    Configure(ManifestJson(R"(["earth"])", 1.0, 0.25));
    const auto after = Run({Box(1)});
    EXPECT_GE(pass.stats().draw_calls, 1u) << "the volume is drawn; the receiver mask rejects it";
    EXPECT_TRUE(after == before);
}

TEST_F(DecalBoxScene, StampWhoseReceiversExcludeTheClassIsUntouched) {
    Upload({});
    Configure(ManifestJson(R"(["metal"])", 1.0, 0.25));
    const auto after = Run({Box(1)});
    EXPECT_GE(pass.stats().draw_calls, 1u);
    EXPECT_TRUE(after == before);
}

TEST_F(DecalBoxScene, AuthoredReceiversFollowThePassMask) {
    Configure(ManifestJson(R"(["metal"])", 1.0, 0.0));
    Upload({.authored = true});
    pass.set_authored_receiver_mask(0);
    EXPECT_TRUE(Run({Box(1)}) == before) << "an authored part with no class mask receives nothing";
    Upload({.authored = true});
    pass.set_authored_receiver_mask(manifest.ClassBit("metal"));
    const auto after = Run({Box(1)});
    EXPECT_GT(AlbedoDelta(after, kCentre, kCentre), 60);
    Upload({.authored = true});
    pass.set_authored_receiver_mask(manifest.ClassBit("earth"));
    EXPECT_TRUE(Run({Box(1)}) == before) << "a class the stamp does not accept stays masked";
}

TEST_F(DecalBoxScene, AngleFadeRemovesDecalsFromSurfacesTurnedAway) {
    // Fade runs from 40 degrees (full) to 75 degrees (none) between receiver normal and axis.
    std::array<int, 4> delta{};
    const std::array<float, 4> tilts = {0.0f, 30.0f, 58.0f, 80.0f};
    for (std::size_t i = 0; i < tilts.size(); ++i) {
        Upload({.tilt_deg = tilts[i]});
        Configure(ManifestJson(R"(["earth"])", 0.0, 0.0));
        delta[i] = AlbedoDelta(Run({Box(1)}), kCentre, kCentre);
    }
    EXPECT_GT(delta[0], 60);
    EXPECT_EQ(delta[0], delta[1]) << "inside the start angle the coverage is full";
    EXPECT_GT(delta[2], 0);
    EXPECT_LT(delta[2], delta[1]) << "between start and end the coverage is partial";
    EXPECT_EQ(delta[3], 0) << "beyond the end angle nothing is written";
}

TEST_F(DecalBoxScene, ReorientationKeepsTheReceiverNormalOnTheStampPlateau) {
    // A receiver tilted 30 degrees away from the decal axis. A decal that simply replaced the
    // surface normal with its own axis would move the plateau normal by the full 30 degrees.
    Upload({.tilt_deg = 30.0f});
    Configure(ManifestJson(R"(["earth"])", 4.0, 0.0));
    const auto after = Run({Box(1)});
    EXPECT_GT(AlbedoDelta(after, kCentre, kCentre), 60)
        << "the decal must actually cover the centre";
    EXPECT_LT(NormalAngleDeg(before.normal, after.normal, Index(kCentre, kCentre)), 1.5f);
    // The stamp edge carries relief: at least one covered pixel tilts the normal measurably.
    float max_angle = 0.0f;
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 0; x < kSize; ++x)
            max_angle =
                std::max(max_angle, NormalAngleDeg(before.normal, after.normal, Index(x, y)));
    EXPECT_GT(max_angle, 3.0f) << "the stamp rim reorients the receiver normal";
}

TEST_F(DecalBoxScene, ZeroNormalStrengthLeavesEveryNormalWithinQuantisation) {
    Upload({.tilt_deg = 30.0f});
    Configure(ManifestJson(R"(["earth"])", 0.0, 0.0));
    const auto after = Run({Box(1)});
    EXPECT_GT(TotalAlbedoDelta(after), 0);
    for (std::uint32_t i = 0; i < kSize * kSize; ++i)
        EXPECT_LT(NormalAngleDeg(before.normal, after.normal, static_cast<std::size_t>(i) * 4),
                  1.5f);
}

TEST_F(DecalBoxScene, RoughnessDeltaIsSignedAndStaysInsideTheStamp) {
    Upload({});
    Configure(ManifestJson(R"(["earth"])", 0.0, 0.25));
    auto after = Run({Box(1)});
    EXPECT_GT(after.albedo[Index(kCentre, kCentre) + 3], kBackgroundRoughness + 20);
    EXPECT_EQ(after.albedo[Index(0, 0) + 3], kBackgroundRoughness);
    Upload({});
    Configure(ManifestJson(R"(["earth"])", 0.0, -0.25));
    after = Run({Box(1)});
    EXPECT_LT(after.albedo[Index(kCentre, kCentre) + 3], kBackgroundRoughness - 20);
    EXPECT_EQ(after.albedo[Index(0, 0) + 3], kBackgroundRoughness);
}

TEST_F(DecalBoxScene, NoDecalsLeaveEveryAttachmentByteIdentical) {
    Upload({});
    Configure(ManifestJson(R"(["earth"])", 1.0, 0.25));
    EXPECT_TRUE(Run({}) == before);
    EXPECT_EQ(pass.stats().draw_calls, 0u);

    pass.set_quality(DecalQuality::Off);
    EXPECT_TRUE(Run({Box(1)}) == before);
    EXPECT_EQ(pass.stats().draw_calls, 0u);
    pass.set_quality(DecalQuality::Medium);

    // A decal wholly behind the camera is culled before any GL state changes.
    auto behind = Box(2);
    behind.box_to_world = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 20.0f));
    EXPECT_TRUE(Run({behind}) == before);
    EXPECT_EQ(pass.stats().draw_calls, 0u);
    EXPECT_EQ(pass.stats().culled_by_frustum, 1u);
}

TEST_F(DecalBoxScene, PerFrameCapKeepsTheNearestDecals) {
    Upload({});
    Configure(ManifestJson(R"(["earth"])", 1.0, 0.0));
    std::vector<DecalWorldInstance> many;
    for (std::uint64_t i = 0; i < 300; ++i)
        many.push_back(Box(i));
    pass.set_quality(DecalQuality::Low);
    Run(many);
    EXPECT_EQ(pass.stats().submitted, 300u);
    EXPECT_EQ(pass.stats().drawn, 32u);
    EXPECT_EQ(pass.stats().culled_by_cap, 268u);
    pass.set_quality(DecalQuality::Medium);
    Run(many);
    EXPECT_EQ(pass.stats().drawn, 96u);
    pass.set_quality(DecalQuality::High);
    Run(many);
    EXPECT_EQ(pass.stats().drawn, 256u);
    EXPECT_EQ(pass.stats().culled_by_cap, 44u);
}

TEST_F(DecalBoxScene, SameInputsGiveByteIdenticalOutput) {
    Upload({.tilt_deg = 20.0f});
    Configure(ManifestJson(R"(["earth"])", 2.0, 0.1));
    const auto first = Run({Box(1)});
    Upload({.tilt_deg = 20.0f});
    const auto second = Run({Box(1)});
    EXPECT_TRUE(first == second);
}

} // namespace
