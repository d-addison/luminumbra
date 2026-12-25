#include "../support/UniqueTempPath.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/DiagnosticTargets.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderContext.h"
#include "rendering/Shader.h"
#include "rendering/passes/DebugViewPass.h"
#include "rendering/passes/GroundDecalPass.h"
#include "rendering/passes/ParticlePass.h"
#include "rendering/passes/PlantProcgenPass.h"
#include "rendering/rhi/gl/InspectorImage.h"
#include "rhi_8_fixture.h"
#include "rhi_program_probe.h"
#include <glad/glad.h>

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Pass = DebugViewPass;
using Rhi::Gl::InspectorImage;

std::string Source(std::string_view path) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / path);
    EXPECT_TRUE(input.good());
    std::ostringstream result;
    result << input.rdbuf();
    return result.str();
}

std::string SourceSection(std::string_view path, std::string_view first, std::string_view last) {
    const auto source = Source(path);
    const auto begin = source.find(first);
    const auto end = source.find(last, begin);
    EXPECT_NE(begin, std::string::npos);
    EXPECT_NE(end, std::string::npos);
    if (begin == std::string::npos || end == std::string::npos) {
        return {};
    }
    return source.substr(begin, end - begin);
}

class DiagnosticInspectorGl : public ::testing::Test {
protected:
    void SetUp() override {
        initialized_ = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(initialized_);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window_ = glfwCreateWindow(8, 8, "diagnostic_inspector", nullptr, nullptr);
        ASSERT_NE(window_, nullptr);
        glfwMakeContextCurrent(window_);
        ASSERT_NE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)), 0);
    }
    void TearDown() override {
        if (window_) {
            glfwDestroyWindow(window_);
        }
        if (initialized_) {
            glfwTerminate();
        }
    }

private:
    bool initialized_ = false;
    GLFWwindow* window_ = nullptr;
};

class DiagnosticInspectorFrameGl : public DiagnosticInspectorGl {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(DiagnosticInspectorGl::SetUp());
        graphics_ready_ = true;
        auto& control = Pass::controls();
        control = {};
        control.enabled = true;
        control.inspector_open = true;
        control.refresh = true;
        pass_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass_.init_buffers();
        CreateGBufferTargets(gbuffer_, registry_, 2, 2);
        ASSERT_NE(RenderProbe::Framebuffer(gbuffer_), 0U);
        ctx_.internal_width = 2;
        ctx_.internal_height = 2;
        ctx_.gbuffer_position = gbuffer_.position();
        ctx_.registry = &registry_;
        ctx_.gbuffer_normal = gbuffer_.normal();
        ctx_.gbuffer_albedo = gbuffer_.albedo();
        ctx_.fullscreen.sampled_depth = gbuffer_.depth();
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
        const auto vertex = (root / "g_buffer.vert").string();
        const auto fragment = (root / "g_buffer.frag").string();
        base_ = std::make_unique<Shader>(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(base_->IsValid());
    }
    void TearDown() override {
        if (graphics_ready_) {
            frame_.reset();
            glUseProgram(0);
            pass_.destroy_buffers();
            pass_.reset_shader();
            base_.reset();
            DestroyGBufferTargets(gbuffer_, registry_);
            Pass::controls() = {};
        }
        DiagnosticInspectorGl::TearDown();
    }
    enum class Coverage {
        Complete,
        Unsupported,
        Uninstrumented,
        Discarded,
        Occluded,
        Unknown
    };
    void ReattachCapture(GBufferDiagnosticCapture& capture) {
        ASSERT_TRUE(capture.attach(gbuffer_, {2, 2}));
    }
    void DrawImpostor(GBufferDiagnosticCapture& capture, Coverage coverage) {
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
        const auto vertex = (root / "tree_impostor.vert").string();
        const auto fragment = (root / "tree_impostor.frag").string();
        Shader original(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(original.IsValid());
        capture.unsupported("tree_impostor_fragment_output_unavailable", 3);
        auto* shader = capture.variant(&original, false, {}, true);
        ASSERT_NE(shader, &original);
        ASSERT_NE(shader, nullptr);
        ASSERT_TRUE(shader->IsValid());
        EXPECT_EQ(capture.variant(&original, false, {}, true), shader);
        shader->use();
        shader->setMat4("u_view", glm::mat4(1.0f));
        shader->setMat4("u_proj", glm::mat4(1.0f));
        shader->setVec3("u_cameraPos", glm::vec3(0.0f, 0.0f, 2.0f));
        shader->setFloat("u_radius", 1.0f);
        shader->setVec3("u_center", glm::vec3(0.0f));
        shader->setFloat("u_grid", 1.0f);
        shader->setFloat("u_materialId", 17.0f / 255.0f);
        shader->setInt("u_albedo", 0);
        shader->setInt("u_normal", 1);
        // Two 1x1 atlases and a four-vertex quad bound all work in this fixture.
        std::array<GLuint, 2> textures{};
        glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
        for (std::size_t index = 0; index < textures.size(); ++index) {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
            glBindTexture(GL_TEXTURE_2D, textures[index]);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
            const std::array<GLubyte, 4> texel{
                128, 128, 128, coverage == Coverage::Discarded ? GLubyte{0} : GLubyte{255}};
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texel.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        GLuint vao = 0;
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        for (GLuint column = 0; column < 4; ++column) {
            std::array<GLfloat, 4> value{};
            value[column] = 1.0f;
            glVertexAttrib4fv(column, value.data());
        }
        glVertexAttrib4f(4, 1.0f, 1.0f, 1.0f, 1.0f);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        glViewport(0, 0, 2, 2);
        glDisable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        glDepthMask(GL_TRUE);
        const float depth = coverage == Coverage::Occluded ? 0.75f : 0.25f;
        glClearTexImage(RenderProbe::DepthImage(gbuffer_), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        glEnable(GL_SCISSOR_TEST);
        glScissor(1, 0, 1, 1);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 1);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        std::array<DiagnosticId, 4> pixels{};
        glReadBuffer(GL_COLOR_ATTACHMENT6);
        glReadPixels(0, 0, 2, 2, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels.data());
        const DiagnosticId underlying{1, 1, 3, 257};
        EXPECT_EQ(pixels[0], underlying);
        EXPECT_EQ(pixels[1], coverage == Coverage::Uninstrumented ? DiagnosticId{} : underlying);
        EXPECT_EQ(pixels[2], underlying);
        EXPECT_EQ(pixels[3], underlying);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindVertexArray(0);
        glDeleteVertexArrays(1, &vao);
        glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
        glUseProgram(variant_program_);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
    void BeginCapture(Coverage coverage = Coverage::Complete) {
        frame_ = pass_.begin_frame(ctx_);
        ASSERT_TRUE(frame_);
        auto* capture = GBufferDiagnosticCapture::Current();
        ASSERT_NE(capture, nullptr);
        ASSERT_NO_FATAL_FAILURE(ReattachCapture(*capture));
        auto* variant = capture->variant(base_.get(), false);
        ASSERT_NE(variant, base_.get());
        ASSERT_NE(variant, nullptr);
        ASSERT_TRUE(variant->IsValid());
        variant_program_ = RenderProbe::Program(variant->handle());
        variant->use();
        capture->write(*variant,
                       {.mesh_path = "res/models/rock.obj",
                        .shader_variant = "instanced_static_mesh",
                        .chunk = {-7, 0, 19},
                        .lod = 3,
                        .ownership = DiagnosticOwnership::Live,
                        .pass = DiagnosticPass::GBuffer,
                        .provenance = DiagnosticProvenance::Mesh});
        // Seed one bounded 2x2 capture with exact identities and known AOV values.
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        GLint identity_texture = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                              &identity_texture);
        ASSERT_NE(identity_texture, 0);
        surface_identity_ = static_cast<GLuint>(identity_texture);
        const DiagnosticId id{1, 1, 3, 257};
        glClearTexImage(
            static_cast<GLuint>(identity_texture), 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, id.data());
        if (coverage == Coverage::Uninstrumented || coverage == Coverage::Discarded ||
            coverage == Coverage::Occluded) {
            ASSERT_NO_FATAL_FAILURE(DrawImpostor(*capture, coverage));
        } else if (coverage != Coverage::Complete) {
            capture->write(
                *variant,
                {.mesh_path = "res/models/unknown.obj",
                 .shader_variant = coverage == Coverage::Unsupported ? "instanced_static_mesh"
                                                                     : "unknown_producer",
                 .provenance = coverage == Coverage::Unsupported ? DiagnosticProvenance::Unsupported
                                                                 : DiagnosticProvenance::Mesh});
            const DiagnosticId unsupported_id{2, 2, 0, 257};
            glTextureSubImage2D(static_cast<GLuint>(identity_texture),
                                0,
                                1,
                                0,
                                1,
                                1,
                                GL_RGBA_INTEGER,
                                GL_UNSIGNED_INT,
                                unsupported_id.data());
        }
        const std::array<float, 4> normal{0.5f, 0.5f, 0, 17.0f / 255};
        const std::array<float, 4> albedo{0.2f, 0.4f, 0.6f, 1};
        const float depth = 0.25f;
        glClearTexImage(
            RenderProbe::Name(gbuffer_, gbuffer_.normal()), 0, GL_RGBA, GL_FLOAT, normal.data());
        glClearTexImage(
            RenderProbe::Name(gbuffer_, gbuffer_.albedo()), 0, GL_RGBA, GL_FLOAT, albedo.data());
        glClearTexImage(RenderProbe::DepthImage(gbuffer_), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        capture->detach();
        ASSERT_EQ(capture->complete(),
                  coverage == Coverage::Complete || coverage == Coverage::Unknown);
        ASSERT_TRUE(capture->snapshot_ready());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        GLint current = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        ASSERT_EQ(static_cast<GLuint>(current), variant_program_);
        ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
    void ExpectReleasedProgram() const {
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
        EXPECT_EQ(glIsProgram(variant_program_), GL_FALSE);
        GLint current = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        EXPECT_TRUE(current == 0 || glIsProgram(static_cast<GLuint>(current)) == GL_TRUE);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
    Pass pass_;
    RenderContext ctx_;
    std::shared_ptr<Pass::Frame> frame_;
    GBuffer gbuffer_;
    GLuint surface_identity_ = 0; // Borrowed from the active snapshot, including after detachment.

private:
    bool graphics_ready_ = false;
    RenderResourceRegistry registry_;
    std::unique_ptr<Shader> base_;
    GLuint variant_program_ = 0;
};

class DiagnosticInspectorContributorsGl : public DiagnosticInspectorFrameGl {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(DiagnosticInspectorFrameGl::SetUp());
        producers_ready_ = true;
        ctx_.camera = &camera_;
        ctx_.screen_width = 2;
        ctx_.screen_height = 2;
        plants_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        plants_.init_buffers();
        plants_.set_enabled(true);
        // One rigid quad covers the left half of the bounded 2x2 fixture.
        plants_.set_plants({{{-4, -4, -1}, {0, 0, 1}, {0, 0}, {0.2f, 0.3f, 0.1f}},
                            {{0, -4, -1}, {0, 0, 1}, {0, 0}, {0.2f, 0.3f, 0.1f}},
                            {{0, 4, -1}, {0, 0, 1}, {0, 0}, {0.2f, 0.3f, 0.1f}},
                            {{-4, 4, -1}, {0, 0, 1}, {0, 0}, {0.2f, 0.3f, 0.1f}}},
                           {0, 1, 2, 0, 2, 3},
                           42);
        decals_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        decals_.init_buffers();
        SetScent(true);
    }
    void TearDown() override {
        if (producers_ready_) {
            frame_.reset();
            glUseProgram(0);
            plants_.destroy_buffers();
            plants_.reset_shader();
            decals_.destroy_buffers();
            decals_.reset_shader();
            ReleaseParticles();
        }
        DiagnosticInspectorFrameGl::TearDown();
    }
    void SetScent(bool enabled) {
        decals_.update_scent({.cells = 1,
                              .cell_size = 8,
                              .origin_x = -4,
                              .origin_z = -4,
                              .valid = true,
                              .any_scent = enabled,
                              .rg = {1, 0}});
    }
    void DrawLaterStages() {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        glViewport(0, 0, 2, 2);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        const std::array<float, 3> position{0, 0, -1};
        glClearTexImage(
            RenderProbe::Name(gbuffer_, gbuffer_.position()), 0, GL_RGB, GL_FLOAT, position.data());
        const std::array<GLenum, 4> surface_buffers{
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        glDrawBuffers(static_cast<GLsizei>(surface_buffers.size()), surface_buffers.data());
        // Plants join the G-buffer stage, which tests and writes reversed depth.
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        glDepthMask(GL_TRUE);
        plants_.execute(ctx_, camera_);
        glDisable(GL_DEPTH_TEST);
        const GLenum albedo_buffer = GL_COLOR_ATTACHMENT2;
        glDrawBuffers(1, &albedo_buffer);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        decals_.execute(ctx_);
        glDisable(GL_BLEND);
        glDrawBuffers(static_cast<GLsizei>(surface_buffers.size()), surface_buffers.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    void ReadIdentities(bool forward, std::array<DiagnosticId, 4>& pixels) {
        auto* capture = GBufferDiagnosticCapture::Current();
        ASSERT_NE(capture, nullptr);
        GLuint texture = surface_identity_;
        if (forward) {
            ASSERT_TRUE(capture->attach_forward(RenderProbe::Framebuffer(gbuffer_),
                                                RenderProbe::Name(gbuffer_, gbuffer_.position()),
                                                {2, 2}));
            GLint contributor_texture = 0;
            glGetNamedFramebufferAttachmentParameteriv(RenderProbe::Framebuffer(gbuffer_),
                                                       GL_COLOR_ATTACHMENT6,
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                       &contributor_texture);
            texture = static_cast<GLuint>(contributor_texture);
            capture->detach();
        }
        ASSERT_NE(texture, 0U);
        glGetTextureImage(texture,
                          0,
                          GL_RGBA_INTEGER,
                          GL_UNSIGNED_INT,
                          static_cast<GLsizei>(sizeof(pixels)),
                          pixels.data());
    }
    // One additive emitter whose first particle is a billboard much larger than the
    // 2x2 target, so every pixel is covered and the contributor plane is deterministic.
    // The lit-scene target is a plain RGBA16F colour texture, as in the live pipeline.
    void PrepareParticles() {
        glGenTextures(1, &lit_texture_);
        glBindTexture(GL_TEXTURE_2D, lit_texture_);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, 2, 2);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &lit_fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, lit_fbo_);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, lit_texture_, 0);
        const GLenum buffer = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &buffer);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
                  static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        // Reversed-Z clear depth of zero: the soft-particle fade must not remove the fixture.
        const float clear_depth = 0.0f;
        glClearTexImage(
            RenderProbe::DepthImage(gbuffer_), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &clear_depth);
        const Luminumbra::TestSupport::ScopedTempFile emitter("particle-capture-", ".json");
        {
            std::ofstream out(emitter.Path());
            out << R"({"schema":"luminumbra.particle_emitter.v1","name":"capture_fixture","type":0,)"
                   R"("spawn_rate":400.0,"lifetime":2.0,"origin":[0,0,0],"origin_extent":[0,0,0],)"
                   R"("base_velocity":[0,0,0],"velocity_jitter":0.0,)"
                   R"("size_curve":[20,20,20,20,20],"color_r_curve":[1,1,1,1,1],)"
                   R"("color_g_curve":[1,1,1,1,1],"color_b_curve":[1,1,1,1,1],)"
                   R"("color_a_curve":[1,1,1,1,1],"atlas_layer":0,"blend":"additive"})";
        }
        particles_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        particles_.init_buffers();
        particles_ready_ = true;
        ASSERT_TRUE(particles_.shader()->IsValid());
        ASSERT_NE(particles_.add_emitter(emitter.Path(), {0, 0, -4}),
                  ParticlePass::kInvalidEmitter);
        particles_.rebuild_emitter_descriptors(1337, 120);
        particles_.update(.25f);
        ASSERT_GT(particles_.frame_instance_count(), 0u);
        ctx_.fullscreen.scene.target = RenderProbe::Target(ctx_, lit_fbo_);
        ctx_.point_lights = &no_lights_;
        ctx_.sky_ambient_color = {.3f, .3f, .3f};
    }
    std::size_t DrawParticles() {
        const Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, lit_fbo_);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        return particles_.execute(
            ctx_, camera, ParticlePass::CallerState{.cull_enabled = GL_FALSE});
    }
    bool LitSceneWritten() const {
        std::array<float, 16> pixels{};
        glGetTextureImage(lit_texture_,
                          0,
                          GL_RGBA,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(pixels)),
                          pixels.data());
        return std::any_of(pixels.begin(), pixels.end(), [](float value) { return value > 0.0f; });
    }
    PlantProcgenPass plants_;
    GroundDecalPass decals_;
    ParticlePass particles_;

private:
    void ReleaseParticles() {
        if (particles_ready_) {
            particles_.destroy_buffers();
            particles_.reset_shader();
            particles_ready_ = false;
        }
        glDeleteFramebuffers(1, &lit_fbo_);
        glDeleteTextures(1, &lit_texture_);
        lit_fbo_ = 0;
        lit_texture_ = 0;
    }
    Camera camera_;
    bool producers_ready_ = false;
    bool particles_ready_ = false;
    GLuint lit_texture_ = 0;
    GLuint lit_fbo_ = 0;
    std::vector<PointLight> no_lights_;
};
} // namespace

TEST_F(DiagnosticInspectorContributorsGl, SnapshotRecordsPlantsAndDecalsOnSeparatePlanes) {
    // Inspection is an explicit request for a selected texel; a bare refresh only captures.
    Pass::controls().x = 0;
    Pass::controls().y = 0;
    Pass::request_inspection(Pass::controls());
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    DrawLaterStages();
    std::array<DiagnosticId, 4> surfaces{}, contributors{};
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(false, surfaces));
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(true, contributors));
    const DiagnosticId plant{2, 2, 0, 257};
    const DiagnosticId base{1, 1, 3, 257};
    const DiagnosticId decal{3, 3, 0, 513};
    EXPECT_EQ(surfaces, (std::array<DiagnosticId, 4>{plant, base, plant, base}));
    for (const auto& contributor : contributors) {
        EXPECT_EQ(contributor, decal);
    }
    ASSERT_TRUE(GBufferDiagnosticCapture::Current()->complete());
    Pass::end_frame(frame_, ctx_);
    ExpectReleasedProgram();
    EXPECT_NE(Pass::producer("plant_procgen", true), Pass::ProducerKind::Unsupported);
    EXPECT_EQ(Pass::producer("plant_procgen", true), Pass::ProducerKind::Foliage);
    const auto result = nlohmann::json::parse(Pass::controls().result);
    EXPECT_EQ(result.at("identity_supported"), true);
    const auto& record = result.at("record");
    EXPECT_EQ(record.at("draw").at("shader_variant"), "plant_procgen");
    EXPECT_EQ(record.at("mesh").at("generated"), "plants/batch/42/indices/6");
    const auto hash = Pass::hash_id(plant[0]);
    const std::array<int, 3> draw_color{static_cast<int>(hash & 255U),
                                        static_cast<int>((hash >> 8U) & 255U),
                                        static_cast<int>((hash >> 16U) & 255U)};
    // Render the captured plant texel through the real metadata upload and shader.
    for (const auto& [mode, expected] : std::array<std::pair<int, std::array<int, 3>>, 2>{
             {{Pass::DrawId, draw_color}, {Pass::Producer, {51, 204, 51}}}}) {
        pass_.set_mode(mode);
        glViewport(0, 0, 2, 2);
        pass_.execute(ctx_);
        std::array<GLubyte, 4> color{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, color.data());
        for (std::size_t channel = 0; channel < expected.size(); ++channel) {
            EXPECT_NEAR(color[channel], expected[channel], 1) << mode;
        }
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticInspectorContributorsGl, ParticleBatchWritesTheSnapshotContributorPlane) {
    // The snapshot scope owns a forward target, so the particle draw's attachment must be
    // accepted and its identity must reach every covered pixel of the separate plane.
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    ASSERT_NO_FATAL_FAILURE(PrepareParticles());
    ASSERT_GT(DrawParticles(), 0u);
    EXPECT_TRUE(LitSceneWritten());
    auto* capture = GBufferDiagnosticCapture::Current();
    ASSERT_NE(capture, nullptr);
    EXPECT_FALSE(capture->attachment_failed());
    std::array<DiagnosticId, 4> surfaces{}, contributors{};
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(false, surfaces));
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(true, contributors));
    // Draw 1 is the seeded deferred surface; the particle batch is the next original
    // submission, Live ownership (1) on the Forward pass (2 << 8).
    const DiagnosticId particle{2, 2, 0, 513};
    for (const auto& contributor : contributors) {
        EXPECT_EQ(contributor, particle);
    }
    const DiagnosticId base{1, 1, 3, 257};
    for (const auto& surface : surfaces) {
        EXPECT_EQ(surface, base);
    }
    // Exact attribution replaces the contributor-only fallback, so nothing blocks coverage.
    EXPECT_FALSE(capture->refused());
    EXPECT_TRUE(capture->complete());
    Pass::end_frame(frame_, ctx_);
    ExpectReleasedProgram();
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticInspectorContributorsGl, ParticleBatchWithoutForwardStorageNeverClaimsPixels) {
    // Without a forward target the attachment is refused. The draw may keep its exact
    // metadata only when it is labelled contributor-only and the capture cannot publish.
    ASSERT_NO_FATAL_FAILURE(PrepareParticles());
    DiagnosticTargets targets;
    DiagnosticDrawTable table;
    {
        GBufferDiagnosticCapture capture(targets, table);
        ASSERT_TRUE(capture.attach(gbuffer_, {2, 2}));
        capture.detach();
        ASSERT_TRUE(capture.snapshot_ready());
        ASSERT_GT(DrawParticles(), 0u);
        // Frame output is unchanged by the refusal.
        EXPECT_TRUE(LitSceneWritten());
        EXPECT_TRUE(capture.attachment_failed());
        EXPECT_FALSE(capture.snapshot_ready());
        EXPECT_FALSE(capture.complete());
    }
    const auto document = nlohmann::json::parse(table.json());
    const auto& draws = document.at("draws");
    ASSERT_FALSE(draws.empty());
    for (const auto& draw : draws) {
        EXPECT_NE(draw.at("shader_variant"), "magical_particles");
    }
    EXPECT_EQ(draws.back().at("shader_variant"), "magical_particles:contributor_only");
    EXPECT_EQ(draws.back().at("pass"), DiagnosticPass::Forward);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticInspectorContributorsGl, RefreshWithInactiveProducersRetainsOnlyNewSurfaceIds) {
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    DrawLaterStages();
    Pass::end_frame(frame_, ctx_);
    ExpectReleasedProgram();
    plants_.set_enabled(false);
    SetScent(false);
    // Inspection is an explicit request for a selected texel; a bare refresh only captures.
    Pass::controls().x = 0;
    Pass::controls().y = 0;
    Pass::request_inspection(Pass::controls());
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    DrawLaterStages();
    std::array<DiagnosticId, 4> surfaces{}, contributors{};
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(false, surfaces));
    ASSERT_NO_FATAL_FAILURE(ReadIdentities(true, contributors));
    const DiagnosticId base{1, 1, 3, 257};
    for (const auto& surface : surfaces) {
        EXPECT_EQ(surface, base);
    }
    for (const auto& contributor : contributors) {
        EXPECT_EQ(contributor, DiagnosticId{});
    }
    Pass::end_frame(frame_, ctx_);
    ExpectReleasedProgram();
    const auto record = nlohmann::json::parse(Pass::controls().result).at("record");
    EXPECT_EQ(record.at("draw").at("shader_variant"), "instanced_static_mesh");
}

TEST_F(DiagnosticInspectorFrameGl, CaptureTeardownGatherRestoreAndLaterDisplayKeepValidPrograms) {
    // Inspection is an explicit request for a selected texel; a bare refresh only captures.
    Pass::controls().x = 0;
    Pass::controls().y = 0;
    Pass::request_inspection(Pass::controls());
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    Pass::end_frame(frame_, ctx_);
    EXPECT_FALSE(frame_);
    ExpectReleasedProgram();
    const auto& control = Pass::controls();
    ASSERT_FALSE(control.result.empty());
    const auto result = nlohmann::json::parse(control.result);
    EXPECT_EQ(result.at("record").at("mesh").at("path"), "res/models/rock.obj");
    EXPECT_EQ(result.at("probe").at("material"), 17);
    EXPECT_EQ(result.at("probe").at("depth_hardware"), 0.25f);
    EXPECT_EQ(result.at("identity_complete"), true);
    EXPECT_EQ(control.status.find("Identity snapshot (complete coverage)"), 0U);
    const auto captured_result = control.result;
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    Pass::end_frame(frame_, ctx_);
    pass_.set_mode(Pass::DrawId);
    glViewport(0, 0, 2, 2);
    pass_.execute(ctx_);
    std::array<GLubyte, 4> color{};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, color.data());
    const auto hash = Pass::hash_id(1);
    for (std::size_t channel = 0; channel < 3; ++channel) {
        EXPECT_NEAR(color[channel], (hash >> (channel * 8)) & 255U, 1);
    }
    EXPECT_EQ(control.result, captured_result);
    ExpectReleasedProgram();
}

TEST_F(DiagnosticInspectorFrameGl, MixedCoverageStaysDisplayedAndReportsIncompleteIdentity) {
    for (const auto coverage :
         {Coverage::Unsupported, Coverage::Uninstrumented, Coverage::Unknown}) {
        for (const bool inspect_unsupported : {false, true}) {
            auto& control = Pass::controls();
            control.refresh = true;
            control.x = inspect_unsupported ? 1 : 0;
            control.y = 1;
            Pass::request_inspection(control);
            ASSERT_NO_FATAL_FAILURE(BeginCapture(coverage));
            Pass::end_frame(frame_, ctx_);
            ExpectReleasedProgram();
            EXPECT_NE(control.status.find("incomplete coverage"), std::string::npos);
            ASSERT_FALSE(control.result.empty());
            const auto result = nlohmann::json::parse(control.result);
            EXPECT_EQ(result.at("identity_complete"), false);
            EXPECT_EQ(result.at("identity_supported"), !inspect_unsupported);
            if (!inspect_unsupported) {
                EXPECT_EQ(result.at("record").at("mesh").at("path"), "res/models/rock.obj");
                EXPECT_EQ(result.at("probe").at("draw"), 1);
            } else if (coverage == Coverage::Uninstrumented) {
                EXPECT_TRUE(result.at("record").is_null());
            } else {
                EXPECT_EQ(result.at("record").at("draw").at("id"), 2);
            }
            pass_.set_mode(Pass::DrawId);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, 8, 8);
            pass_.execute(ctx_);
            std::array<GLubyte, 32> colors{};
            glReadPixels(0, 0, 8, 1, GL_RGBA, GL_UNSIGNED_BYTE, colors.data());
            const auto hash = Pass::hash_id(1);
            for (std::size_t channel = 0; channel < 3; ++channel) {
                EXPECT_NEAR(colors[channel], (hash >> (channel * 8)) & 255U, 1);
            }
            // The unsupported texel spans both stripes of the six-pixel hatch.
            EXPECT_EQ(colors[16], 255);
            EXPECT_EQ(colors[17], 0);
            EXPECT_EQ(colors[18], 255);
            EXPECT_NEAR(colors[28], 0.15 * 255, 1);
            EXPECT_EQ(colors[29], 0);
            EXPECT_NEAR(colors[30], 0.15 * 255, 1);
            EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        }
    }
}

TEST_F(DiagnosticInspectorFrameGl, RefusedCaptureReleasesTheCurrentVariant) {
    ASSERT_NO_FATAL_FAILURE(BeginCapture(Coverage::Unsupported));
    GBufferDiagnosticCapture::Current()->abort();
    Pass::end_frame(frame_, ctx_);
    EXPECT_FALSE(frame_);
    EXPECT_EQ(Pass::controls().result, "Snapshot refused: incomplete or unsupported coverage");
    ExpectReleasedProgram();
}

TEST_F(DiagnosticInspectorFrameGl,
       UninstrumentedCutoutsAndOccludedFragmentsKeepUnderlyingIdentity) {
    for (const auto coverage : {Coverage::Discarded, Coverage::Occluded}) {
        auto& control = Pass::controls();
        control.refresh = true;
        control.x = 1;
        control.y = 1;
        Pass::request_inspection(control);
        ASSERT_NO_FATAL_FAILURE(BeginCapture(coverage));
        Pass::end_frame(frame_, ctx_);
        ASSERT_FALSE(control.result.empty());
        const auto result = nlohmann::json::parse(control.result);
        EXPECT_EQ(result.at("identity_complete"), false);
        EXPECT_EQ(result.at("identity_supported"), true);
        EXPECT_EQ(result.at("probe").at("draw"), 1);
        ExpectReleasedProgram();
    }
}

TEST_F(DiagnosticInspectorFrameGl, UnsafeVariantAndWriterFallbacksRefusePartialSnapshots) {
    // Exercise every fallback with a live attachment, including both writer entry points.
    for (int refusal = 0; refusal < 10; ++refusal) {
        SCOPED_TRACE(refusal);
        Pass::controls().refresh = true;
        ASSERT_NO_FATAL_FAILURE(BeginCapture());
        auto* capture = GBufferDiagnosticCapture::Current();
        ASSERT_NE(capture, nullptr);
        ASSERT_NO_FATAL_FAILURE(ReattachCapture(*capture));
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
        const auto vertex = (root / "tree_impostor.vert").string();
        const auto fragment = (root / "tree_impostor.frag").string();
        Shader original(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(original.IsValid());
        if (refusal == 0) {
            EXPECT_EQ(capture->variant(nullptr, false, {}, true), nullptr);
        } else if (refusal == 1) {
            Shader invalid("missing-diagnostic.vert", "missing-diagnostic.frag");
            EXPECT_EQ(capture->variant(&invalid, false, {}, true), &invalid);
        } else if (refusal == 2) {
            // An uninstrumented shader cannot satisfy an identity-writing request.
            EXPECT_EQ(capture->variant(&original, false), &original);
        } else if (refusal == 3) {
            EXPECT_EQ(capture->variant(&original, false, {"a", "b", "c", "d"}, true), &original);
        } else if (refusal == 4) {
            EXPECT_EQ(capture->variant(&original, false, {std::string(65, 'x')}, true), &original);
        } else if (refusal == 5) {
            EXPECT_EQ(capture->variant(&original, false, {"missing_output"}, true), &original);
        } else if (refusal == 6) {
            // The existing identity variant plus the zero-id variants below exhaust the bounded
            // budget. Every key is distinct, so none is served from the cache.
            std::vector<std::vector<std::string>> feedbacks{{}};
            const std::vector<std::string> names{"vQuadUV", "vViewDir", "vPrevClip", "vViewPos"};
            for (const auto& first : names) {
                feedbacks.push_back({first});
            }
            for (const auto& first : names) {
                for (const auto& second : names) {
                    if (first != second) {
                        feedbacks.push_back({first, second});
                    }
                }
            }
            std::size_t cached = 1;
            for (const auto& feedback : feedbacks) {
                for (const bool ladder : {false, true}) {
                    if (cached == GBufferDiagnosticCapture::kMaxVariants) {
                        break;
                    }
                    ASSERT_NE(capture->variant(&original, ladder, feedback, true), &original);
                    ++cached;
                }
            }
            ASSERT_EQ(cached, GBufferDiagnosticCapture::kMaxVariants);
            // A cache hit remains valid at capacity, but one more distinct program refuses.
            EXPECT_NE(capture->variant(&original, false, {}, true), &original);
            EXPECT_EQ(
                capture->variant(&original, false, {"vPrevClip", "vViewPos", "vViewDir"}, true),
                &original);
        } else if (refusal == 7) {
            auto* zero = capture->variant(&original, false, {}, true);
            ASSERT_NE(zero, &original);
            ASSERT_NE(zero, nullptr);
            capture->write(*zero, {.mesh_path = {}, .shader_variant = "instanced_static_mesh"});
        } else if (refusal == 8) {
            capture->write(original, {.mesh_path = {}, .shader_variant = "instanced_static_mesh"});
        } else {
            original.use();
            capture->write_current({.mesh_path = {}, .shader_variant = "instanced_static_mesh"});
        }
        capture->detach();
        EXPECT_FALSE(capture->snapshot_ready());
        EXPECT_FALSE(capture->complete());
        Pass::end_frame(frame_, ctx_);
        EXPECT_EQ(Pass::controls().result, "Snapshot refused: incomplete or unsupported coverage");
        ExpectReleasedProgram();
    }
}

TEST_F(DiagnosticInspectorFrameGl, InvalidStorageOrRefusedMetadataCannotDisplayPartialSnapshot) {
    for (const bool storage_failure : {false, true}) {
        Pass::controls().refresh = true;
        ASSERT_NO_FATAL_FAILURE(BeginCapture(Coverage::Unsupported));
        auto* capture = GBufferDiagnosticCapture::Current();
        ASSERT_NE(capture, nullptr);
        if (storage_failure) {
            EXPECT_FALSE(capture->attach(GBuffer{}, {2, 2}));
        } else {
            capture->unsupported("");
            EXPECT_TRUE(capture->refused());
        }
        EXPECT_FALSE(capture->snapshot_ready());
        EXPECT_FALSE(capture->complete());
        Pass::end_frame(frame_, ctx_);
        EXPECT_EQ(Pass::controls().result, "Snapshot refused: incomplete or unsupported coverage");
        ExpectReleasedProgram();
    }
}

TEST_F(DiagnosticInspectorFrameGl, AbandonedCaptureReleasesTheCurrentVariant) {
    ASSERT_NO_FATAL_FAILURE(BeginCapture());
    frame_.reset();
    EXPECT_EQ(Pass::controls().result, "Snapshot aborted");
    ExpectReleasedProgram();
}

TEST(DiagnosticInspector, CaptureTeardownUnbindsBeforeDeletingVariants) {
    const auto finish = SourceSection(
        "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp", "void finish(", "\nprivate:");
    const auto unbind = finish.find("AttributedGl::UseProgram(glUseProgram, 0U);");
    ASSERT_NE(unbind, std::string::npos);
    EXPECT_LT(unbind, finish.find("capture_.reset();"));
    const auto abandon = SourceSection(
        "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp", "~Frame()", "void finish(");
    EXPECT_NE(abandon.find("AttributedGl::UseProgram(glUseProgram, 0U);"), std::string::npos);
}

TEST(DiagnosticInspector, ProducerMappingIncludesUnknownAndExplicitUnsupported) {
    using Kind = Pass::ProducerKind;
    const std::array<std::pair<std::string_view, Kind>, 16> cases = {{
        {"terrain_mdi", Kind::Terrain},
        {"terrain_mdi_ladder", Kind::Terrain},
        {"live_terrain_mdi", Kind::Unsupported},
        {"legacy_far_terrain", Kind::Terrain},
        {"tree_impostor", Kind::Impostor},
        {"foliage_ladder", Kind::Foliage},
        {"plant_procgen", Kind::Foliage},
        {"plant_procgen_ladder", Kind::Unsupported},
        {"plant_procgen_unknown", Kind::Unsupported},
        {"instanced_static_mesh", Kind::Static},
        {"skinned_mesh_ladder", Kind::Static},
        {"static_asset", Kind::Static},
        {"far_volume", Kind::FarVolume},
        {"g_buffer_ladder_far", Kind::FarVolume},
        {"", Kind::Unsupported},
        {"future_producer", Kind::Unsupported},
    }};
    for (const auto& [variant, expected] : cases) {
        EXPECT_EQ(Pass::producer(variant, true), expected) << variant;
        EXPECT_EQ(Pass::producer(variant, false), Kind::Unsupported) << variant;
    }
}

TEST(DiagnosticInspector, StableHashHasFixedUnsignedArithmeticVectors) {
    EXPECT_EQ(Pass::hash_id(0), 0U);
    EXPECT_EQ(Pass::hash_id(1), 0x9e3779b1U);
    EXPECT_EQ(Pass::hash_id(2), 0x3c6ef362U);
    EXPECT_EQ(Pass::hash_id(std::numeric_limits<std::uint32_t>::max()), 0x61c8864fU);
}

TEST(DiagnosticInspector, JoinRetainsExactDrawMeshChunkLodOwnerPassAndPath) {
    DiagnosticDrawTable table;
    DiagnosticId id{};
    ASSERT_TRUE(table.submit({.mesh_path = "res/models/rock.obj",
                              .shader_variant = "instanced_static_mesh_ladder",
                              .chunk = {-7, 0, 19},
                              .lod = 3,
                              .ownership = DiagnosticOwnership::LadderFar,
                              .pass = DiagnosticPass::GBuffer,
                              .provenance = DiagnosticProvenance::Mesh},
                             id));
    const auto document = nlohmann::json::parse(table.json());
    const auto record = nlohmann::json::parse(Pass::join(table.json(), id));
    ASSERT_FALSE(record.is_null());
    EXPECT_EQ(record.at("mesh").at("path"), "res/models/rock.obj");
    EXPECT_EQ(record.at("draw").at("chunk"), (std::array<int, 3>{-7, 0, 19}));
    EXPECT_EQ(record.at("draw").at("lod"), 3);
    EXPECT_EQ(record.at("draw").at("ownership"), 3);
    EXPECT_EQ(record.at("draw").at("pass"), 1);
    for (std::size_t channel = 0; channel < id.size(); ++channel) {
        auto mismatch = id;
        ++mismatch[channel];
        EXPECT_TRUE(Pass::join(document.dump(), mismatch).empty());
    }
    EXPECT_TRUE(Pass::join(document.dump(), {}).empty());
    EXPECT_TRUE(Pass::join("{}", id).empty());
}

TEST(DiagnosticInspector, UnsupportedRecordRemainsLabelledInTheJoin) {
    DiagnosticDrawTable table;
    DiagnosticId id{};
    ASSERT_TRUE(table.submit({.mesh_path = {},
                              .shader_variant = "tree_impostor_fragment_output_unavailable",
                              .chunk = {},
                              .lod = 3,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::GBuffer,
                              .provenance = DiagnosticProvenance::Unsupported},
                             id));
    const auto record = nlohmann::json::parse(Pass::join(table.json(), id));
    EXPECT_EQ(record.at("draw").at("supported"), false);
    EXPECT_EQ(record.at("mesh").at("path"), "");
    EXPECT_EQ(record.at("mesh").at("provenance"), 4);
}

TEST(DiagnosticInspector, ModesAndZeroUnsupportedHatchAreWiredToTheShaderAndLegend) {
    EXPECT_EQ(Pass::None, 0);
    EXPECT_EQ(Pass::Position, 5);
    EXPECT_EQ(Pass::DrawId, 6);
    EXPECT_EQ(Pass::MeshId, 7);
    EXPECT_EQ(Pass::Lod, 8);
    EXPECT_EQ(Pass::Chunk, 9);
    EXPECT_EQ(Pass::Producer, 10);
    EXPECT_EQ(Pass::MeshPath, 11);
    const auto shader = Source("res/shaders/debug_view.frag");
    for (const auto* text : {"id.x == 0u",
                             "metadata.y == 0u",
                             "unsupportedColor()",
                             "u_mode == 6",
                             "u_mode == 7",
                             "u_mode == 8",
                             "u_mode == 9",
                             "u_mode == 10",
                             "metadata.z == 2u",
                             "metadata.z == 3u"}) {
        EXPECT_NE(shader.find(text), std::string::npos) << text;
    }
    const auto widget = Source("src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp");
    EXPECT_NE(widget.find("Magenta hatch: zero / unresolved / unsupported"), std::string::npos);
    const auto registry = Source("src/luminumbra_client/app/RegisterDeveloperWidgets.cpp");
    EXPECT_NE(registry.find("DebugViewPass::close_inspector("), std::string::npos);
}

TEST(DiagnosticInspector, DisabledAndIdleFramesAreNoOpsWithoutAGraphicsContext) {
    auto& control = Pass::controls();
    control = {};
    Pass pass;
    const RenderContext ctx{};
    control.refresh = true;
    EXPECT_FALSE(pass.begin_frame(ctx));
    EXPECT_TRUE(control.refresh);
    pass.set_mode(Pass::DrawId);
    EXPECT_EQ(pass.mode(), Pass::None);
    pass.execute(ctx);
    pass.set_mode(Pass::None);
    control.enabled = true;
    control.refresh = false;
    EXPECT_FALSE(pass.begin_frame(ctx));
    control.refresh = true;
    RenderContext replay;
    replay.frozen_replay = true;
    EXPECT_FALSE(pass.begin_frame(replay));
    EXPECT_FALSE(pass.begin_frame(ctx));
    EXPECT_EQ(control.status, "Debug shader unavailable");
    control = {};
}

TEST(DiagnosticInspector, SinglePixelGatherHasNoPlaneReadbackAndChecksBoundsBeforeSampling) {
    const auto implementation = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    EXPECT_EQ(implementation.find("glReadPixels"), std::string::npos);
    EXPECT_EQ(implementation.find("glGetTexImage"), std::string::npos);
    EXPECT_EQ(implementation.find("glGetTextureImage"), std::string::npos);
    EXPECT_EQ(implementation.find("glGetTextureSubImage"), std::string::npos);
    EXPECT_NE(implementation.find("glViewportIndexedf(0, 0, 0, 9, 9)"), std::string::npos);
    EXPECT_NE(implementation.find(
                  "glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(InspectorPixel)"),
              std::string::npos);
    EXPECT_LT(implementation.find("!control.inspector_open || control.x < 0"),
              implementation.find("read_inspector_pixel(m_snapshot"));
    const auto shader = Source("res/shaders/debug_view.frag");
    for (const auto* text : {"texelFetch(gIdentity, pixel, 0)",
                             "texelFetch(gAlbedo, pixel, 0)",
                             "texelFetch(gNormalMaterial, pixel, 0)",
                             "texelFetch(gDepth, pixel, 0)"}) {
        EXPECT_NE(shader.find(text), std::string::npos) << text;
    }
}

TEST(DiagnosticInspector, IdentityDrawRequiresOwnedInspectorStorage) {
    const auto draw = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                    "void DebugView::execute(",
                                    "void DebugView::bind_sources(");
    EXPECT_NE(draw.find("identity_view && (!m_snapshot || m_snapshot->sample_buffer == 0)"),
              std::string::npos);
    EXPECT_EQ(draw.find("inspector_open"), std::string::npos);
    EXPECT_LT(
        draw.find("storage_binding.emplace();"),
        draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_snapshot->sample_buffer)"));
    EXPECT_LT(draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_snapshot->sample_buffer)"),
              draw.find("AttributedGl::Submit("));
    const auto storage = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                       "struct InspectorStorageBinding",
                                       "struct InspectorBindings");
    EXPECT_NE(storage.find("glBindBufferRange(GL_SHADER_STORAGE_BUFFER,"), std::string::npos);
    EXPECT_NE(
        storage.find(
            "glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, static_cast<GLuint>(indexed_storage))"),
        std::string::npos);
    EXPECT_NE(storage.find("glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(storage))"),
              std::string::npos);
}

TEST(DiagnosticInspector, InspectorStorageRefusesMissingPartialAndOversizedStores) {
    const auto begin = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                     "std::shared_ptr<DebugView::Frame> DebugView::begin_frame(",
                                     "void DebugView::end_frame(");
    const auto storage = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                       "bool DebugView::prepare_inspector_storage()",
                                       "std::shared_ptr<DebugView::Frame> DebugView::begin_frame(");
    EXPECT_NE(storage.find("glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(InspectorPixel), &empty, "
                           "GL_STREAM_READ)"),
              std::string::npos);
    EXPECT_NE(storage.find("if (m_snapshot->sample_buffer == 0) {\n                control.status"),
              std::string::npos);
    EXPECT_LT(storage.find("if (sample_bytes != sizeof(InspectorPixel))"),
              storage.find("return true;"));
    EXPECT_LT(begin.find("m_snapshot->ready = false;"),
              begin.find("if (opengl && !prepare_inspector_storage())"));
    EXPECT_LT(begin.find("if (opengl && !prepare_inspector_storage())"),
              begin.find("return std::make_shared<Frame>"));
    EXPECT_LT(begin.find("if (!m_snapshot->targets.reset() || !m_snapshot->contributors.reset())"),
              begin.find("m_snapshot->draws.clear();"));
    EXPECT_NE(begin.find("Identity attachment still leased"), std::string::npos);
    EXPECT_LT(begin.find("if (!control.inspector_open)"), begin.find("inspect_snapshot(ctx)"));
    EXPECT_NE(begin.find("control.inspect_requested = false;"), std::string::npos);
}

TEST(DiagnosticInspector, DisplayReadinessIsSeparateFromPublicationCompleteness) {
    const auto frame = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                     "class DebugView::Frame",
                                     "std::string DebugView::join(");
    EXPECT_LT(frame.find("const bool ready = capture_->snapshot_ready();"),
              frame.find("capture_.reset();"));
    EXPECT_LT(frame.find("identity_complete = capture_->complete();"),
              frame.find("capture_.reset();"));
    EXPECT_LT(frame.find("if (!ready)"), frame.find("pass_.finish_frame(ctx);"));
    EXPECT_NE(frame.find("controls().status = controls().result ="), std::string::npos);
    EXPECT_NE(frame.find("Snapshot refused: incomplete or unsupported coverage"),
              std::string::npos);
    EXPECT_LT(frame.find("return;"), frame.find("pass_.finish_frame(ctx);"));
    const auto coverage =
        SourceSection("src/luminumbra_client/rendering/rhi/gl/DiagnosticTargets.cpp",
                      "bool GBufferDiagnosticCapture::complete() const",
                      "Shader* GBufferDiagnosticCapture::variant(");
    EXPECT_NE(
        coverage.find("state_->captured && !state_->framebuffer && !state_->attachment_lease"),
        std::string::npos);
    EXPECT_NE(
        coverage.find("!state_->failed && !state_->refused && state_->table.complete_coverage()"),
        std::string::npos);
}

TEST(DiagnosticInspector, DeferredSnapshotIncludesPlantsAndDecalsBeforeUninstrumentedWriters) {
    const auto dispatch = SourceSection("src/luminumbra_client/rendering/RenderPipeline.cpp",
                                        "void RenderPipeline::dispatch_stages(",
                                        "RenderPipeline::stage_executor_table()");
    EXPECT_NE(dispatch.find("if (diagnostic_frame && node == \"ground_decals\")"),
              std::string::npos);
    EXPECT_LT(dispatch.find("(this->*fn)(camera);"), dispatch.find("DebugViewPass::end_frame("));
    const auto stages = SourceSection("src/luminumbra_client/rendering/RenderPipeline.cpp",
                                      "RenderPipeline::stage_executor_table()",
                                      "void RenderPipeline::execute_stage_shadow(");
    EXPECT_LT(stages.find("{\"gbuffer\","), stages.find("{\"plant_procgen\","));
    EXPECT_LT(stages.find("{\"plant_procgen\","), stages.find("{\"ground_decals\","));
    EXPECT_LT(stages.find("{\"ground_decals\","), stages.find("{\"ssao\","));
    EXPECT_LT(stages.find("{\"ground_decals\","), stages.find("{\"lighting\","));
    const auto frame = SourceSection(
        "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp", "~Frame()", "void finish(");
    EXPECT_EQ(frame.find("finish_frame("), std::string::npos);
    EXPECT_NE(frame.find("Snapshot aborted"), std::string::npos);
}

TEST(DiagnosticInspector, FinalizationResolvesCurrentGBufferAttachments) {
    const auto dispatch = SourceSection("src/luminumbra_client/rendering/RenderPipeline.cpp",
                                        "void RenderPipeline::dispatch_stages(",
                                        "RenderPipeline::stage_executor_table()");
    EXPECT_LT(dispatch.find("(this->*fn)(camera);"),
              dispatch.find(
                  "DebugViewPass::end_frame(diagnostic_frame, make_debug_view_context(camera))"));
    const auto frame = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                     "class DebugView::Frame",
                                     "std::string DebugView::join(");
    EXPECT_EQ(frame.find("ctx_"), std::string::npos);
    EXPECT_NE(frame.find("pass_.finish_frame(ctx);"), std::string::npos);
    const auto context = SourceSection("src/luminumbra_client/rendering/RenderPipeline.cpp",
                                       "RenderContext RenderPipeline::make_debug_view_context(",
                                       "RenderContext RenderPipeline::make_ground_decal_context(");
    EXPECT_NE(context.find("const GBuffer& gb = m_gbuffer_pass->gbuffer();"), std::string::npos);
    EXPECT_NE(context.find("gb.position()"), std::string::npos);
    EXPECT_NE(context.find("gb.normal()"), std::string::npos);
    EXPECT_NE(context.find("gb.albedo()"), std::string::npos);
    EXPECT_NE(context.find("gb.depth()"), std::string::npos);
}

TEST(DiagnosticInspector, EmptyRepeatedAndAbandonedFramesCannotPublish) {
    const auto end = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                   "void DebugView::end_frame(",
                                   "bool Gl::read_inspector_pixel(");
    EXPECT_LT(end.find("if (frame)"), end.find("frame->finish(ctx);"));
    EXPECT_LT(end.find("frame->finish(ctx);"), end.find("frame.reset();"));
    const auto finish = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                      "void finish(",
                                      "std::string DebugView::join(");
    EXPECT_LT(finish.find("if (!capture_)"), finish.find("capture_->complete()"));
    EXPECT_LT(finish.find("return;"), finish.find("capture_->complete()"));
    const auto abandoned = SourceSection(
        "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp", "~Frame()", "void finish(");
    EXPECT_NE(abandoned.find("if (capture_)"), std::string::npos);
    EXPECT_NE(abandoned.find("controls().status = controls().result = \"Snapshot aborted\""),
              std::string::npos);
    EXPECT_EQ(abandoned.find("finish_frame("), std::string::npos);
}

TEST_F(DiagnosticInspectorGl, FixedReadbackCopiesOneRecordAndRestoresCallerBinding) {
    const Pass::InspectorPixel expected{.id = {1, 2, 3, 259},
                                        .albedo = {0.1f, 0.2f, 0.3f, 17.0f},
                                        .normal_depth = {-1.0f, 0.0f, 0.0f, 0.25f}};
    const std::array<Pass::InspectorPixel, 2> records = {expected, Pass::InspectorPixel{}};
    std::array<GLuint, 2> buffers{};
    glGenBuffers(2, buffers.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[0]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(records), records.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[1]);
    Pass::InspectorPixel actual;
    ASSERT_TRUE(Rhi::Gl::read_inspector_pixel(buffers[0], actual));
    EXPECT_FALSE(Rhi::Gl::read_inspector_pixel(0, actual));
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(actual) - 1, nullptr, GL_STATIC_DRAW);
    EXPECT_FALSE(Rhi::Gl::read_inspector_pixel(buffers[1], actual));
    EXPECT_EQ(actual.id, expected.id);
    EXPECT_EQ(actual.albedo, expected.albedo);
    EXPECT_EQ(actual.normal_depth, expected.normal_depth);
    GLint binding = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
    EXPECT_EQ(static_cast<GLuint>(binding), buffers[1]);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteBuffers(2, buffers.data());
}

TEST_F(DiagnosticInspectorGl, ShaderGatherUsesTheRequestedTexelForEveryAov) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    const auto vertex = (root / "fullscreen_tri.vert").string();
    const auto fragment = (root / "debug_view.frag").string();
    Shader normal_shader(vertex.c_str(), fragment.c_str());
    ASSERT_TRUE(normal_shader.IsValid());
    EXPECT_EQ(glGetUniformLocation(RenderProbe::Program(normal_shader.handle()), "gIdentity"), -1);
    Shader shader(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_VIEWS 1"});
    ASSERT_TRUE(shader.IsValid());
    EXPECT_GE(glGetUniformLocation(RenderProbe::Program(shader.handle()), "gIdentity"), 0);

    const std::array<DiagnosticId, 4> ids = {{{1, 1, 0, 257}, {9, 4, 2, 257}, {}, {}}};
    const std::array<std::array<float, 4>, 4> albedo = {
        {{0, 0, 0, 0}, {0.2f, 0.4f, 0.6f, 1}, {}, {}}};
    const std::array<std::array<float, 4>, 4> normal = {
        {{0, 0, 0, 0}, {0.5f, 0.5f, 0, 17.0f / 255}, {}, {}}};
    const std::array<float, 4> depth = {0, 0.25f, 0, 0};
    std::array<GLuint, 5> textures{};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    const std::array<GLenum, 4> internal_formats = {GL_RGBA32UI, GL_RGBA32F, GL_RGBA32F, GL_R32F};
    const std::array<GLenum, 4> formats = {GL_RGBA_INTEGER, GL_RGBA, GL_RGBA, GL_RED};
    const std::array<const void*, 4> inputs = {
        ids.data(), normal.data(), albedo.data(), depth.data()};
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, textures[index]);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_formats[index], 2, 2);
        glTexSubImage2D(GL_TEXTURE_2D,
                        0,
                        0,
                        0,
                        2,
                        2,
                        formats[index],
                        index == 0 ? GL_UNSIGNED_INT : GL_FLOAT,
                        inputs[index]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    GLuint framebuffer = 0;
    GLuint buffer = 0;
    GLuint vao = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glBindTexture(GL_TEXTURE_2D, textures[4]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
    glFramebufferTexture2D(
        GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[4], 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(Pass::InspectorPixel), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, buffer);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    const std::array<int, 5> indices = {2, 1, 2, 3, 0};
    for (std::size_t unit = 0; unit < indices.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, textures[static_cast<std::size_t>(indices[unit])]);
    }
    shader.use();
    shader.setInt("gPosition", 0);
    shader.setInt("gNormalMaterial", 1);
    shader.setInt("gAlbedo", 2);
    shader.setInt("gDepth", 3);
    shader.setInt("u_inspect", 1);
    shader.setInt("u_pixelX", 1);
    shader.setInt("u_pixelY", 0);
    glViewport(0, 0, 1, 1);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    Pass::InspectorPixel pixel;
    ASSERT_TRUE(Rhi::Gl::read_inspector_pixel(buffer, pixel));
    EXPECT_EQ(pixel.id, ids[1]);
    EXPECT_EQ(pixel.albedo, (std::array<float, 4>{0.2f, 0.4f, 0.6f, 17}));
    EXPECT_EQ(pixel.normal_depth, (std::array<float, 4>{0, 0, 1, 0.25f}));
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    GLuint metadata_buffer = 0;
    GLuint metadata_texture = 0;
    glGenBuffers(1, &metadata_buffer);
    glGenTextures(1, &metadata_texture);
    std::array<DiagnosticId, 20> metadata{};
    metadata[18] = ids[1];
    metadata[19] = {7, 4, 1, 0};
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_BUFFER, metadata_texture);
    glBindBuffer(GL_TEXTURE_BUFFER, metadata_buffer);
    glBufferData(GL_TEXTURE_BUFFER, sizeof(metadata), metadata.data(), GL_STATIC_DRAW);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, metadata_buffer);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, textures[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids[1].data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    shader.setInt("u_inspect", 0);
    shader.setInt("u_identityReady", 1);
    const auto check_color = [](const std::array<int, 3>& expected) {
        glDrawArrays(GL_TRIANGLES, 0, 3);
        std::array<unsigned char, 4> color{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, color.data());
        for (std::size_t channel = 0; channel < expected.size(); ++channel) {
            EXPECT_NEAR(color[channel], expected[channel], 1);
        }
    };
    const auto hashed_color = [](std::uint32_t value) {
        const auto hash = Pass::hash_id(value);
        return std::array<int, 3>{static_cast<int>(hash & 255U),
                                  static_cast<int>((hash >> 8U) & 255U),
                                  static_cast<int>((hash >> 16U) & 255U)};
    };
    for (const auto& [mode, value] :
         std::array<std::pair<int, std::uint32_t>, 5>{{{Pass::DrawId, 9},
                                                       {Pass::MeshId, 4},
                                                       {Pass::Lod, 2 + 1},
                                                       {Pass::Chunk, 7},
                                                       {Pass::MeshPath, 4}}}) {
        shader.setInt("u_mode", mode);
        check_color(hashed_color(value));
    }
    {
        // LOD 0 is the common level; it must not render as black.
        auto lod0_id = ids[1];
        lod0_id[2] = 0;
        metadata[18] = lod0_id;
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, lod0_id.data());
        shader.setInt("u_mode", Pass::Lod);
        const auto lod0 = hashed_color(1);
        EXPECT_GT(lod0[0] + lod0[1] + lod0[2], 0);
        check_color(lod0);
        metadata[18] = ids[1];
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids[1].data());
    }
    shader.setInt("u_mode", Pass::Producer);
    const std::array<std::array<int, 3>, 6> producer_colors = {{{255, 0, 255},
                                                                {179, 102, 26},
                                                                {26, 204, 230},
                                                                {51, 204, 51},
                                                                {230, 204, 51},
                                                                {77, 77, 255}}};
    for (std::size_t kind = 0; kind < producer_colors.size(); ++kind) {
        metadata[19][1] = static_cast<std::uint32_t>(kind);
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
        check_color(producer_colors[kind]);
    }
    metadata[19][1] = 4;
    for (const auto& [owner, color] : std::array<std::pair<std::uint32_t, std::array<int, 3>>, 3>{
             {{1, {230, 204, 51}}, {2, {161, 143, 36}}, {3, {103, 92, 23}}}}) {
        auto owned_id = ids[1];
        owned_id[3] = (owned_id[3] & ~255U) | owner;
        metadata[18] = owned_id;
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, owned_id.data());
        check_color(color);
    }
    metadata[18] = ids[1];
    glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids[1].data());
    shader.setInt("u_mode", Pass::MeshPath);
    for (const auto& [provenance, color] :
         std::array<std::pair<std::uint32_t, std::array<int, 3>>, 4>{
             {{0, {255, 0, 255}}, {2, {255, 102, 13}}, {3, {26, 102, 255}}, {4, {255, 0, 255}}}}) {
        metadata[19][2] = provenance;
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(metadata), metadata.data());
        check_color(color);
    }
    const DiagnosticId zero{};
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, zero.data());
    shader.setInt("u_mode", Pass::DrawId);
    check_color({255, 0, 255});
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteTextures(1, &metadata_texture);
    glDeleteBuffers(1, &metadata_buffer);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
}

TEST(DiagnosticInspector, AllBoundedDrawIdsHaveDistinctStableRgbHashes) {
    std::array<std::uint32_t, 65536> colors{};
    for (std::size_t index = 0; index < colors.size(); ++index) {
        colors[index] = Pass::hash_id(static_cast<std::uint32_t>(index + 1)) & 0xffffffU;
    }
    std::sort(colors.begin(), colors.end());
    EXPECT_EQ(std::adjacent_find(colors.begin(), colors.end()), colors.end());
}

TEST(DiagnosticInspector, JoinRefusesPartialUnknownAndOversizedMetadata) {
    const DiagnosticId id = {1, 1, 0, 257};
    for (const auto* text : {"",
                             "{",
                             "[]",
                             "null",
                             "{\"draws\":{},\"meshes\":[]}",
                             "{\"schema\":1,\"draws\":[{}],\"meshes\":[{}]}",
                             "{\"schema\":2,\"draws\":[{}],\"meshes\":[{}]}"}) {
        EXPECT_TRUE(Pass::join(text, id).empty()) << text;
    }
    const std::string oversized(16 * 1024 * 1024 + 1, ' ');
    EXPECT_TRUE(Pass::join(oversized, id).empty());
    EXPECT_EQ(Pass::producer("foliage_unknown", true), Pass::ProducerKind::Unsupported);
    EXPECT_EQ(Pass::producer("live_terrain_mdi_unsupported", true),
              Pass::ProducerKind::Unsupported);
    // The classifier must recognise the spellings live terrain actually submits.
    EXPECT_NE(Source("src/luminumbra_client/rendering/RenderPipeline.cpp")
                  .find("ladder ? \"terrain_mdi_ladder\" : \"terrain_mdi\""),
              std::string::npos);
}

TEST(DiagnosticInspector, EveryNamedIdentityModeIsSharedByPanelAndCommandLine) {
    const std::array<std::pair<std::string_view, int>, 6> cases = {
        {{"draw-id", Pass::DrawId},
         {"mesh-id", Pass::MeshId},
         {"lod", Pass::Lod},
         {"chunk", Pass::Chunk},
         {"producer-owner", Pass::Producer},
         {"mesh-path", Pass::MeshPath}}};
    for (const auto& [name, mode] : cases) {
        EXPECT_EQ(Pass::identity_mode(name), mode);
    }
    EXPECT_EQ(Pass::identity_mode("off"), Pass::None);
    EXPECT_EQ(Pass::identity_mode("unknown"), Pass::None);
    EXPECT_EQ(Pass::identity_mode(""), Pass::None);
    const auto client = Source("src/luminumbra_client/main_client.cpp");
    EXPECT_NE(client.find("Rendering::DebugViewPass::identity_mode(dv)"), std::string::npos);
    const auto widget = Source("src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp");
    EXPECT_NE(widget.find("Pass::identity_mode_names.data()"), std::string::npos);
}

TEST(DiagnosticInspector, DefaultShaderRetainsTheExistingInterfaceAndInstructions) {
    std::istringstream lines(Source("res/shaders/debug_view.frag"));
    std::string line;
    bool diagnostic = false;
    int blocks = 0;
    std::uint64_t hash = 14695981039346656037ULL;
    while (std::getline(lines, line)) {
        if (line == "#ifdef LUMIN_DIAG_VIEWS") {
            diagnostic = true;
            ++blocks;
        } else if (diagnostic && line == "#endif") {
            diagnostic = false;
        } else if (!diagnostic && !line.empty()) {
            line += '\n';
            for (const char character : line) {
                hash = (hash ^ static_cast<unsigned char>(character)) * 1099511628211ULL;
            }
        }
    }
    EXPECT_EQ(blocks, 3);
    EXPECT_FALSE(diagnostic);
    EXPECT_EQ(hash, 0xc185b52e84860ecaULL);
}

TEST(DiagnosticInspector, CompetingCaptureRetainsOwnershipAndThePendingRequest) {
    DiagnosticTargets targets;
    DiagnosticDrawTable table;
    GBufferDiagnosticCapture capture(targets, table);
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.refresh = true;
    Pass pass;
    EXPECT_FALSE(pass.begin_frame(RenderContext{}));
    EXPECT_TRUE(control.refresh);
    EXPECT_EQ(control.status, "Another diagnostic capture owns this frame");
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), &capture);
    EXPECT_EQ(targets.texture(), 0U);
    control = {};
}

TEST(DiagnosticInspector, CyclePreservesLegacyOffPathAndVisitsEveryEnabledView) {
    auto& control = Pass::controls();
    control = {};
    int legacy = Pass::None;
    for (int expected = Pass::Albedo; expected <= Pass::Position; ++expected) {
        Pass::cycle_mode(legacy);
        EXPECT_EQ(legacy, expected);
        EXPECT_EQ(control.view, Pass::None);
    }
    Pass::cycle_mode(legacy);
    EXPECT_EQ(legacy, Pass::None);
    EXPECT_FALSE(control.refresh);
    legacy = std::numeric_limits<int>::max();
    Pass::cycle_mode(legacy);
    EXPECT_EQ(legacy, Pass::None);
    legacy = -1;
    Pass::cycle_mode(legacy);
    EXPECT_EQ(legacy, Pass::None);
    control.enabled = true;
    legacy = Pass::Position;
    for (int expected = Pass::DrawId; expected <= Pass::Overdraw; ++expected) {
        Pass::cycle_mode(legacy);
        EXPECT_EQ(control.view, expected);
        EXPECT_EQ(legacy, Pass::None);
    }
    EXPECT_TRUE(control.refresh);
    Pass::cycle_mode(legacy);
    EXPECT_EQ(control.view, Pass::None);
    control = {};
}

TEST(DiagnosticInspector, MaterialConversionRefusesNonfiniteFractionalAndOutOfRangeValues) {
    std::uint32_t output = 42;
    for (const float value : {std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity(),
                              -1.0f,
                              0.5f,
                              256.0f,
                              1e38f}) {
        EXPECT_FALSE(Pass::decode_material(value, output));
        EXPECT_EQ(output, 42U);
    }
    EXPECT_TRUE(Pass::decode_material(0, output));
    EXPECT_EQ(output, 0U);
    EXPECT_TRUE(Pass::decode_material(255, output));
    EXPECT_EQ(output, 255U);
    const auto source = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    EXPECT_NE(source.find("m_snapshot->sample_fbo == 0 || m_snapshot->sample_texture == 0"),
              std::string::npos);
    EXPECT_LT(source.find("m_snapshot->sample_fbo == 0 || m_snapshot->sample_texture == 0"),
              source.find("glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_snapshot->sample_fbo)"));
    EXPECT_NE(source.find("glBufferData(GL_TEXTURE_BUFFER, 0, nullptr, GL_STATIC_DRAW)"),
              std::string::npos);
    EXPECT_LT(source.find("if (metadata_bytes != 0)"), source.find("metadata.data(),"));
    // A failed zoom target drops only the zoom target; a bad sample buffer drops the buffer.
    const std::array<std::pair<const char*, const char*>, 2> refusals = {
        std::make_pair("if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)",
                       "m_snapshot->reset_zoom();"),
        std::make_pair("if (sample_bytes != sizeof(InspectorPixel))",
                       "m_snapshot->reset_sample();")};
    for (const auto& [refusal, reset] : refusals) {
        const auto start = source.find(refusal);
        ASSERT_NE(start, std::string::npos);
        const auto end = source.find("return;", start);
        ASSERT_NE(end, std::string::npos);
        EXPECT_LT(source.find(reset, start), end);
    }
}

TEST(DiagnosticInspector, ViewportConversionAppliesDpiAndReducedRenderScaleOnce) {
    for (const double dpi : {1.0, 1.5, 2.0}) {
        Pass::Controls control;
        control.enabled = true;
        control.inspector_open = true;
        control.armed = true;
        control.extent = {600, 300}; // 0.5 render scale, including letterboxed output.
        const Pass::Viewport viewport{.window_width = 1400 / dpi,
                                      .window_height = 800 / dpi,
                                      .framebuffer = {1400, 800},
                                      .left = 100,
                                      .top = 100,
                                      .width = 1200,
                                      .height = 600};
        ASSERT_TRUE(Pass::select_pixel(control, 701 / dpi, 303 / dpi, viewport));
        EXPECT_EQ(control.x, 300);
        EXPECT_EQ(control.y, 101);
        EXPECT_TRUE(control.inspect_requested);
        EXPECT_TRUE(control.refresh);
        ASSERT_TRUE(Pass::select_pixel(control, 100 / dpi, 100 / dpi, viewport));
        EXPECT_EQ(control.x, 0);
        EXPECT_EQ(control.y, 0);
        ASSERT_TRUE(Pass::select_pixel(control, 1299.5 / dpi, 699.5 / dpi, viewport));
        EXPECT_EQ(control.x, 599);
        EXPECT_EQ(control.y, 299);
    }
}

TEST(DiagnosticInspector, ViewportRefusalsPreserveSelectionAndPendingState) {
    Pass::Controls control;
    control.enabled = true;
    control.inspector_open = true;
    control.armed = true;
    control.extent = {600, 300};
    control.x = 42;
    control.y = 17;
    control.result = "previous result";
    const Pass::Viewport viewport{.window_width = 1400,
                                  .window_height = 800,
                                  .framebuffer = {1400, 800},
                                  .left = 100,
                                  .top = 100,
                                  .width = 1200,
                                  .height = 600};
    const auto expect_unchanged = [&control] {
        EXPECT_EQ(control.x, 42);
        EXPECT_EQ(control.y, 17);
        EXPECT_FALSE(control.refresh);
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_EQ(control.result, "previous result");
    };
    for (const auto& point :
         std::array<std::array<double, 2>, 8>{{{99, 100},
                                               {100, 99},
                                               {1300, 100},
                                               {100, 700},
                                               {-1, 200},
                                               {200, -1},
                                               {std::numeric_limits<double>::infinity(), 200},
                                               {200, std::numeric_limits<double>::quiet_NaN()}}}) {
        EXPECT_FALSE(Pass::select_pixel(control, point[0], point[1], viewport));
        expect_unchanged();
    }
    for (const int gate : {0, 1, 2}) {
        auto disarmed = control;
        if (gate == 0) {
            disarmed.armed = false;
        } else if (gate == 1) {
            disarmed.inspector_open = false;
        } else {
            disarmed.enabled = false;
        }
        EXPECT_FALSE(Pass::select_pixel(disarmed, 700, 300, viewport));
        EXPECT_EQ(disarmed.x, 42);
        EXPECT_EQ(disarmed.y, 17);
        EXPECT_FALSE(disarmed.inspect_requested);
        EXPECT_FALSE(disarmed.refresh);
    }
    for (const int invalid : {0, 1, 2, 3, 4, 5, 6, 7}) {
        auto broken = viewport;
        if (invalid == 0) {
            broken.window_width = 0;
        } else if (invalid == 1) {
            broken.window_height = -1;
        } else if (invalid == 2) {
            broken.framebuffer = {};
        } else if (invalid == 3) {
            broken.width = 0;
        } else if (invalid == 4) {
            broken.height = std::numeric_limits<double>::quiet_NaN();
        } else if (invalid == 5) {
            broken.left = -1;
        } else if (invalid == 6) {
            broken.width = 1400;
        } else {
            broken.top = 900;
        }
        EXPECT_FALSE(Pass::select_pixel(control, 700, 300, broken));
        expect_unchanged();
    }
    control.extent = {};
    EXPECT_FALSE(Pass::select_pixel(control, 700, 300, viewport));
    expect_unchanged();
    control.extent = {std::numeric_limits<std::uint32_t>::max(), 1};
    EXPECT_FALSE(Pass::select_pixel(control, 700, 300, viewport));
    expect_unchanged();
}

TEST(DiagnosticInspector, ClipboardPayloadIsExactlySchemaOneAndRefusesInvalidSamples) {
    const Pass::InspectorPixel pixel{
        .id = {42, 7, 2, 259}, .albedo = {0.25f, 0.5f, 1, 17}, .normal_depth = {0, 1, 0, 0.75f}};
    const auto json = Pass::pixel_json({3840, 1600}, 100, 900, pixel);
    ASSERT_FALSE(json.empty());
    const auto probe = nlohmann::json::parse(json);
    EXPECT_EQ(probe,
              (nlohmann::json{{"schema", 1},
                              {"origin", "top_left"},
                              {"width", 3840},
                              {"height", 1600},
                              {"x", 100},
                              {"y", 900},
                              {"background", false},
                              {"id", pixel.id},
                              {"draw", 42},
                              {"mesh", 7},
                              {"lod", 2},
                              {"ownership", 3},
                              {"pass", 1},
                              {"albedo_linear", {0.25, 0.5, 1}},
                              {"normal_view", {0, 1, 0}},
                              {"depth_hardware", 0.75},
                              {"material", 17},
                              {"non_finite", false}}));
    EXPECT_FALSE(probe.contains("probe"));
    EXPECT_TRUE(Pass::pixel_json({3840, 1600}, -1, 900, pixel).empty());
    EXPECT_TRUE(Pass::pixel_json({3840, 1600}, 100, 1600, pixel).empty());
    EXPECT_TRUE(Pass::pixel_json({}, 0, 0, pixel).empty());
    auto invalid = pixel;
    invalid.id[3] |= 1U << 16U;
    EXPECT_TRUE(Pass::pixel_json({3840, 1600}, 100, 900, invalid).empty());
    invalid = pixel;
    invalid.albedo[3] = 1e38f;
    EXPECT_TRUE(Pass::pixel_json({3840, 1600}, 100, 900, invalid).empty());
    invalid = pixel;
    invalid.normal_depth[3] = std::numeric_limits<float>::infinity();
    const auto nonfinite = nlohmann::json::parse(Pass::pixel_json({10, 10}, 0, 0, invalid));
    EXPECT_EQ(nonfinite.at("depth_hardware"), nullptr);
    EXPECT_EQ(nonfinite.at("non_finite"), true);
    const auto widget = Source("src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp");
    EXPECT_NE(widget.find("ImGui::SetClipboardText(control.probe_json.c_str())"),
              std::string::npos);
}

namespace {
// Counts the actual public GL entry point, including unexpected reads on closed/idle frames.
class InspectorReadbacks {
public:
    InspectorReadbacks() {
        current() = this;
        glGetBufferSubData = read;
        glMemoryBarrier = barrier;
        glDrawArrays = draw;
    }
    ~InspectorReadbacks() {
        glGetBufferSubData = original_;
        glMemoryBarrier = original_barrier_;
        glDrawArrays = original_draw_;
        current() = nullptr;
    }
    InspectorReadbacks(const InspectorReadbacks&) = delete;
    InspectorReadbacks& operator=(const InspectorReadbacks&) = delete;
    unsigned int count = 0;
    GLsizeiptr bytes = 0;
    unsigned draws = 0;
    unsigned synchronized = 0;
    Pass::InspectorPixel pixel{};

private:
    static InspectorReadbacks*& current() {
        static InspectorReadbacks* counter = nullptr;
        return counter;
    }
    static void APIENTRY draw(GLenum mode, GLint first, GLsizei count) {
        auto& counter = *current();
        counter.original_draw_(mode, first, count);
        ++counter.draws;
        counter.barriers_ = 0;
    }
    static void APIENTRY barrier(GLbitfield bits) {
        auto& counter = *current();
        counter.original_barrier_(bits);
        counter.barriers_ |= bits;
    }
    static void APIENTRY read(GLenum target, GLintptr offset, GLsizeiptr size, void* data) {
        auto& counter = *current();
        ++counter.count;
        counter.bytes += size;
        counter.original_(target, offset, size, data);
        constexpr GLbitfield required =
            GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT;
        if (counter.draws && (counter.barriers_ & required) == required &&
            target == GL_SHADER_STORAGE_BUFFER && offset == 0 && size == sizeof(counter.pixel)) {
            std::memcpy(&counter.pixel, data, sizeof(counter.pixel));
            ++counter.synchronized;
        }
        counter.barriers_ = 0;
    }
    GLbitfield barriers_ = 0;
    decltype(glDrawArrays) original_draw_ = glDrawArrays;
    decltype(glMemoryBarrier) original_barrier_ = glMemoryBarrier;
    decltype(glGetBufferSubData) original_ = glGetBufferSubData;
};

class DiagnosticViewportGl : public DiagnosticInspectorGl {
protected:
    void SetUp() override {
        DiagnosticInspectorGl::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        Pass::controls() = {};
        CreateGBufferTargets(gbuffer_, registry_, 9, 9);
        ASSERT_NE(RenderProbe::Framebuffer(gbuffer_), 0U);
        pass_.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass_.init_buffers();
        ctx_.screen_width = 18;
        ctx_.screen_height = 18;
        ctx_.internal_width = 9;
        ctx_.internal_height = 9;
        ctx_.gbuffer_normal = gbuffer_.normal();
        ctx_.registry = &registry_;
        ctx_.gbuffer_albedo = gbuffer_.albedo();
        ctx_.fullscreen.sampled_depth = gbuffer_.depth();
        ctx_.gbuffer_position = gbuffer_.position();
        ctx_.frame_index = 123;
        ctx_.view[3][0] = 7;
        ctx_.gbuffer_projection[0][0] = 2;
        paint_live(64, 17, 0.25f);
        auto& control = Pass::controls();
        control.enabled = true;
        control.inspector_open = true;
        control.armed = true;
        control.x = 4;
        control.y = 4;
    }
    void TearDown() override {
        pass_.destroy_buffers();
        pass_.reset_shader();
        if (RenderProbe::Framebuffer(gbuffer_) != 0) {
            DestroyGBufferTargets(gbuffer_, registry_);
        }
        Pass::controls() = {};
        DiagnosticInspectorGl::TearDown();
    }
    void paint_live(unsigned char red, unsigned char material, float depth) const {
        const std::array<unsigned char, 4> albedo = {red, 128, 255, 255};
        const std::array<unsigned char, 4> normal = {128, 128, 0, material};
        glClearTexImage(RenderProbe::Name(gbuffer_, gbuffer_.albedo()),
                        0,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        albedo.data());
        glClearTexImage(RenderProbe::Name(gbuffer_, gbuffer_.normal()),
                        0,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        normal.data());
        glClearTexImage(RenderProbe::DepthImage(gbuffer_), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    }
    void capture(bool inspect, bool close_before_finish = false) {
        auto& control = Pass::controls();
        control.refresh = true;
        if (inspect) {
            Pass::request_inspection(control);
        }
        auto frame = pass_.begin_frame(ctx_);
        ASSERT_TRUE(frame);
        auto* producer = GBufferDiagnosticCapture::Current();
        ASSERT_NE(producer, nullptr);
        ASSERT_TRUE(producer->attach(gbuffer_, {9, 9}));
        const auto shaders = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
        Shader base((shaders / "g_buffer.vert").string().c_str(),
                    (shaders / "g_buffer.frag").string().c_str());
        ASSERT_TRUE(base.IsValid());
        auto* variant = producer->variant(&base, false);
        ASSERT_NE(variant, nullptr);
        ASSERT_NE(variant, &base);
        producer->write(*variant,
                        {.mesh_path = "res/models/rock.obj",
                         .shader_variant = "instanced_static_mesh",
                         .chunk = {7, 8, 9},
                         .lod = 2,
                         .ownership = DiagnosticOwnership::Live,
                         .pass = DiagnosticPass::GBuffer,
                         .provenance = DiagnosticProvenance::Mesh});
        GLint identity_texture = 0;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                              &identity_texture);
        const DiagnosticId id = {1, 1, 2, 257};
        glClearTexImage(
            static_cast<GLuint>(identity_texture), 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, id.data());
        producer->detach();
        ASSERT_TRUE(producer->complete());
        if (close_before_finish) {
            control.inspector_open = false;
        }
        Pass::end_frame(frame, ctx_);
        ASSERT_FALSE(frame);
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
    RenderResourceRegistry registry_;
    GBuffer gbuffer_;
    Pass pass_;
    RenderContext ctx_;
};
} // namespace

TEST_F(DiagnosticViewportGl, FreezeKeepsImageCameraAndDrawTableFromOneFrame) {
    InspectorReadbacks readbacks;
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    auto& control = Pass::controls();
    ASSERT_FALSE(control.probe_json.empty()) << control.result;
    const auto original = nlohmann::json::parse(control.result);
    ASSERT_TRUE(control.image_texture);
    control.frozen = true;
    paint_live(192, 31, 0.75f);
    ctx_.view[3][0] = 999;
    ctx_.gbuffer_projection[0][0] = 11;
    ctx_.frame_index = 456;
    // A separate live table reuses draw 1 for another mesh; frozen lookup must stay local.
    DiagnosticDrawTable live_draws;
    DiagnosticId live_id{};
    GBufferDiagnosticCapture live(live_draws);
    ASSERT_TRUE(live_draws.submit({.mesh_path = "res/models/tree.obj",
                                   .shader_variant = "instanced_static_mesh",
                                   .chunk = {-1, -2, -3},
                                   .lod = 2,
                                   .ownership = DiagnosticOwnership::Live,
                                   .pass = DiagnosticPass::GBuffer,
                                   .provenance = DiagnosticProvenance::Mesh},
                                  live_id));
    Pass::request_inspection(control);
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), &live);
    ASSERT_FALSE(control.probe_json.empty()) << control.result;
    EXPECT_EQ(nlohmann::json::parse(control.result), original);
    EXPECT_EQ(original.at("frame"), 123);
    EXPECT_EQ(original.at("view")[12], 7);
    EXPECT_EQ(original.at("projection")[0], 2);
    EXPECT_EQ(original.at("record").at("mesh").at("path"), "res/models/rock.obj");
    EXPECT_EQ(original.at("record").at("draw").at("chunk"), (std::array<int, 3>{7, 8, 9}));
    EXPECT_NEAR(original.at("probe").at("albedo_linear")[0].get<float>(), 64.0f / 255, 1e-6f);
    EXPECT_EQ(original.at("probe").at("material"), 17);
    EXPECT_EQ(original.at("probe").at("depth_hardware"), 0.25);
    EXPECT_EQ(readbacks.count, 2U);
    EXPECT_EQ(readbacks.bytes, 96);
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_EQ(readbacks.count, 2U);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticViewportGl, ZoomIsNineNearestTexelsWithOnlyOnePixelReadback) {
    // An off-centre top-row texel detects orientation, neighbourhood and filtering mistakes.
    const std::array<unsigned char, 4> distinctive = {255, 0, 64, 255};
    glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, distinctive.data());
    InspectorReadbacks readbacks;
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    const auto& control = Pass::controls();
    ASSERT_TRUE(control.zoom_texture);
    glBindTexture(GL_TEXTURE_2D, InspectorImage::resolve(control.zoom_texture));
    GLint filter = 0;
    GLint width = 0;
    GLint height = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &filter);
    EXPECT_EQ(filter, GL_NEAREST);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &filter);
    EXPECT_EQ(filter, GL_NEAREST);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    EXPECT_EQ(width, 9);
    EXPECT_EQ(height, 9);
    std::array<std::array<unsigned char, 4>, 81> texels{};
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    EXPECT_EQ(texels[73], distinctive);
    EXPECT_EQ(texels[40], (std::array<unsigned char, 4>{64, 128, 255, 255}));
    EXPECT_EQ(readbacks.count, 1U);
    EXPECT_EQ(readbacks.bytes, 48);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticViewportGl, ClosedIdleInvalidAndReplayRequestsNeverReadBack) {
    InspectorReadbacks readbacks;
    auto& control = Pass::controls();
    control.inspector_open = false;
    control.frozen = true;
    capture(false);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(readbacks.count, 0U);
    EXPECT_FALSE(control.image_texture);
    EXPECT_FALSE(control.frozen);
    EXPECT_TRUE(control.probe_json.empty());
    control.inspector_open = true;
    control.frozen = true;
    capture(true, true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(readbacks.count, 0U);
    EXPECT_FALSE(control.image_texture);
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_FALSE(control.frozen);
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_TRUE(control.probe_json.empty());
    control.inspector_open = true;
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(readbacks.count, 1U);
    control.frozen = true;
    Pass::request_inspection(control);
    control.inspector_open = false;
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_FALSE(control.inspect_requested);
    // Closing releases the frozen frame; reopening needs a new frozen capture.
    EXPECT_FALSE(control.frozen);
    EXPECT_FALSE(control.image_texture);
    EXPECT_EQ(readbacks.count, 1U);
    control.inspector_open = true;
    control.frozen = true;
    capture(false);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(control.frozen);
    EXPECT_EQ(readbacks.count, 1U);
    for (const int invalid : {-1, 9, std::numeric_limits<int>::max()}) {
        control.x = invalid;
        Pass::request_inspection(control);
        EXPECT_FALSE(pass_.begin_frame(ctx_));
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_EQ(readbacks.count, 1U);
        EXPECT_TRUE(control.probe_json.empty());
    }
    control.x = 4;
    Pass::request_inspection(control);
    ctx_.frozen_replay = true;
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_EQ(readbacks.count, 1U);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(DiagnosticInspector, ClosedInspectorDropsAPendingReplayRequestOnEveryClosePath) {
    // Replay views return from begin_frame before the live-capture admission, so the closed
    // inspector cleanup must clear a pending request itself or execute would consume it.
    for (const int view : {Pass::Overdraw, Pass::Wireframe}) {
        for (const bool through_widget : {true, false}) {
            SCOPED_TRACE(view);
            SCOPED_TRACE(through_widget);
            Pass pass;
            auto& control = Pass::controls();
            control = {};
            control.enabled = true;
            control.view = view;
            control.inspector_open = true;
            control.x = 4;
            control.y = 4;
            Pass::request_inspection(control);
            ASSERT_TRUE(control.inspect_requested);
            if (through_widget) {
                Pass::close_inspector(control);
                EXPECT_FALSE(control.inspect_requested);
            } else {
                // Any caller that only clears the flag gets the same result from the pass.
                control.inspector_open = false;
            }
            EXPECT_FALSE(pass.begin_frame(RenderContext{}));
            EXPECT_FALSE(control.inspect_requested);
            control.inspector_open = true;
            EXPECT_FALSE(pass.begin_frame(RenderContext{}));
            EXPECT_FALSE(control.inspect_requested) << "reopening resurrected a closed request";
            control = {};
        }
    }
    const auto begin = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                     "std::shared_ptr<DebugView::Frame> DebugView::begin_frame(",
                                     "void DebugView::end_frame(");
    const auto closed = begin.find("if (!control.inspector_open) {");
    ASSERT_NE(closed, std::string::npos);
    EXPECT_LT(closed, begin.find("if (Pass::geometry_requested())"));
    EXPECT_LT(begin.find("control.inspect_requested = false;", closed),
              begin.find("if (Pass::geometry_requested())"));
}

TEST_F(DiagnosticViewportGl, OutputResizeAndRenderScaleInvalidatePendingSelectionAndFrozenFrame) {
    for (const int resize_case : {0, 1, 2}) {
        InspectorReadbacks readbacks;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        auto& control = Pass::controls();
        control.frozen = true;
        const auto image = InspectorImage::resolve(control.image_texture);
        const auto zoom = InspectorImage::resolve(control.zoom_texture);
        ASSERT_NE(image, 0U);
        ASSERT_NE(zoom, 0U);
        Pass::request_inspection(control);
        if (resize_case == 0) {
            ++ctx_.internal_width;
        } else if (resize_case == 1) {
            ++ctx_.screen_width;
        } else {
            // Window notification invalidates before the debounced attachments change size.
            Pass::invalidate_selection(control);
            EXPECT_TRUE(control.frame_invalidated);
        }
        EXPECT_FALSE(pass_.begin_frame(ctx_));
        EXPECT_FALSE(control.frame_invalidated);
        EXPECT_EQ(readbacks.count, 1U);
        EXPECT_FALSE(control.frozen);
        EXPECT_FALSE(control.refresh);
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_EQ(control.x, -1);
        EXPECT_EQ(control.y, -1);
        EXPECT_TRUE(control.result.empty());
        EXPECT_TRUE(control.probe_json.empty());
        EXPECT_FALSE(control.image_texture);
        EXPECT_FALSE(control.zoom_texture);
        EXPECT_EQ(glIsTexture(image), GL_FALSE);
        EXPECT_EQ(glIsTexture(zoom), GL_FALSE);
        EXPECT_NE(control.status.find("Resize invalidated"), std::string::npos);
        ctx_.screen_width = 18;
        ctx_.internal_width = 9;
        control.extent = {9, 9};
        control.output = {18, 18};
        control.x = 4;
        control.y = 4;
    }
}

TEST_F(DiagnosticViewportGl, MissingMismatchedAndPartialImagesRefuseWithoutPublishingOrReading) {
    InspectorReadbacks readbacks;
    const auto original_context = ctx_;
    GLuint partial = 0;
    glGenTextures(1, &partial);
    glBindTexture(GL_TEXTURE_2D, partial);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
    for (const int invalid : {0, 1, 2, 3, 4}) {
        ctx_ = original_context;
        if (invalid == 0) {
            ctx_.gbuffer_normal = {};
        } else if (invalid == 1) {
            ctx_.gbuffer_albedo = {};
        } else if (invalid == 2) {
            ctx_.fullscreen.sampled_depth = {};
        } else if (invalid == 3) {
            ctx_.gbuffer_normal = ctx_.gbuffer_position; // Unsupported RGB format.
        } else {
            ctx_.gbuffer_albedo = RenderProbe::Texture(
                ctx_, "gbuffer_albedo", partial); // Correct format, incomplete extent.
        }
        auto& control = Pass::controls();
        control.frozen = true;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        EXPECT_FALSE(control.frozen);
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_FALSE(control.image_texture);
        EXPECT_FALSE(control.zoom_texture);
        EXPECT_TRUE(control.probe_json.empty());
        EXPECT_EQ(control.result, "Snapshot image storage unavailable");
        EXPECT_EQ(readbacks.count, 0U);
    }
    ctx_ = original_context;
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_FALSE(Pass::controls().probe_json.empty());
    EXPECT_EQ(readbacks.count, 1U);
    glDeleteTextures(1, &partial);
}

TEST_F(DiagnosticViewportGl, CornerZoomClampsEdgesAndKeepsTheRequestedPixelAtItsCentre) {
    const std::array<std::array<int, 2>, 4> corners = {{{0, 0}, {8, 0}, {0, 8}, {8, 8}}};
    const std::array<std::array<unsigned char, 4>, 4> colors = {
        {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}}};
    const std::array<std::size_t, 4> outward_texel = {72, 80, 0, 8};
    glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
    for (std::size_t index = 0; index < corners.size(); ++index) {
        glTexSubImage2D(GL_TEXTURE_2D,
                        0,
                        corners[index][0],
                        8 - corners[index][1],
                        1,
                        1,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        colors[index].data());
    }
    InspectorReadbacks readbacks;
    auto& control = Pass::controls();
    for (std::size_t index = 0; index < corners.size(); ++index) {
        control.x = corners[index][0];
        control.y = corners[index][1];
        if (index == 0) {
            capture(true);
            ASSERT_FALSE(HasFatalFailure());
            control.frozen = true;
        } else {
            Pass::request_inspection(control);
            EXPECT_FALSE(pass_.begin_frame(ctx_));
        }
        ASSERT_FALSE(control.probe_json.empty()) << control.result;
        const auto probe = nlohmann::json::parse(control.probe_json);
        EXPECT_EQ(probe.at("x"), control.x);
        EXPECT_EQ(probe.at("y"), control.y);
        for (std::size_t channel = 0; channel < 3; ++channel) {
            EXPECT_EQ(probe.at("albedo_linear")[channel], colors[index][channel] / 255.0f);
        }
        glBindTexture(GL_TEXTURE_2D, InspectorImage::resolve(control.zoom_texture));
        std::array<std::array<unsigned char, 4>, 81> texels{};
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        EXPECT_EQ(texels[40], colors[index]);
        EXPECT_EQ(texels[outward_texel[index]], colors[index]);
        EXPECT_EQ(readbacks.count, index + 1);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
}

namespace {
class RefuseInspectorImageStorage {
public:
    RefuseInspectorImageStorage() {
        current() = this;
        glTexStorage2D = allocate;
    }
    ~RefuseInspectorImageStorage() {
        glTexStorage2D = original_;
        current() = nullptr;
    }
    RefuseInspectorImageStorage(const RefuseInspectorImageStorage&) = delete;
    RefuseInspectorImageStorage& operator=(const RefuseInspectorImageStorage&) = delete;
    bool refused = false;

private:
    static RefuseInspectorImageStorage*& current() {
        static RefuseInspectorImageStorage* storage = nullptr;
        return storage;
    }
    static void APIENTRY
    allocate(GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height) {
        auto& storage = *current();
        if (!storage.refused && format == GL_RGBA8 && width == 9 && height == 9) {
            storage.refused = true;
            return;
        }
        storage.original_(target, levels, format, width, height);
    }
    decltype(glTexStorage2D) original_ = glTexStorage2D;
};
} // namespace

TEST_F(DiagnosticViewportGl, FailedImageAllocationConsumesTheRequestAndCanBeRetried) {
    InspectorReadbacks readbacks;
    RefuseInspectorImageStorage storage;
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(storage.refused);
    auto& control = Pass::controls();
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_FALSE(control.image_texture);
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_EQ(control.result, "Snapshot image storage unavailable");
    EXPECT_TRUE(control.probe_json.empty());
    EXPECT_EQ(readbacks.count, 0U);
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_EQ(readbacks.count, 0U);
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_FALSE(control.probe_json.empty());
    EXPECT_TRUE(control.image_texture);
    EXPECT_TRUE(control.zoom_texture);
    EXPECT_EQ(readbacks.count, 1U);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticViewportGl, DisableAndDestructionReleaseEveryBorrowedImage) {
    for (const bool disable : {true, false}) {
        auto& control = Pass::controls();
        control.enabled = true;
        control.inspector_open = true;
        control.x = 4;
        control.y = 4;
        InspectorReadbacks readbacks;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        const auto image = InspectorImage::resolve(control.image_texture);
        const auto zoom = InspectorImage::resolve(control.zoom_texture);
        ASSERT_NE(image, 0U);
        ASSERT_NE(zoom, 0U);
        control.frozen = true;
        Pass::request_inspection(control);
        if (disable) {
            control.enabled = false;
            pass_.set_mode(Pass::None);
        } else {
            pass_.destroy_buffers();
        }
        EXPECT_FALSE(control.frozen);
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_FALSE(control.zoom_texture);
        EXPECT_FALSE(control.image_texture);
        EXPECT_EQ(glIsTexture(image), GL_FALSE);
        EXPECT_EQ(glIsTexture(zoom), GL_FALSE);
        EXPECT_TRUE(control.probe_json.empty());
        EXPECT_EQ(readbacks.count, 1U);
    }
}

TEST(DiagnosticInspector, ViewportInputSharesOwnershipGatesAndLeavesMenusAndPanelsAlone) {
    const auto request = SourceSection("src/luminumbra_client/rendering/passes/DebugViewPass.h",
                                       "static void request_inspection(",
                                       "// Resize callers");
    EXPECT_NE(request.find("control.inspect_requested = true;"), std::string::npos);
    EXPECT_NE(request.find("!control.enabled || !control.inspector_open"), std::string::npos);
    const auto input = Source("src/luminumbra_client/app/InputCallbacks.cpp");
    const auto gates = SourceSection("src/luminumbra_client/app/InputCallbacks.cpp",
                                     "bool ViewportPickingAllowed(",
                                     "} // namespace");
    for (const auto* gate : {"DeveloperUiAllowed(app)",
                             "bindings.in_world",
                             "bindings.window_focused",
                             "!app.hud.paused",
                             "diagnostics.enabled",
                             "diagnostics.inspector_open",
                             "diagnostics.armed",
                             "!ui->HasInputInteraction()",
                             "!ui->DeveloperDebuggerVisible()"}) {
        EXPECT_NE(gates.find(gate), std::string::npos) << gate;
    }
    const auto ownership = SourceSection("src/luminumbra_client/app/InputCallbacks.cpp",
                                         "void RefreshInputOwnership(",
                                         "void char_callback(");
    EXPECT_NE(ownership.find("ownership.interactive_panel || ViewportPickingAllowed(b)"),
              std::string::npos);
    const auto callback = SourceSection("src/luminumbra_client/app/InputCallbacks.cpp",
                                        "void mouse_button_callback(",
                                        "void window_focus_callback(");
    EXPECT_LT(callback.find("ViewportPickingAllowed(b)"), callback.find("select_pixel("));
    EXPECT_LT(callback.find("button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS"),
              callback.find("select_pixel("));
    EXPECT_LT(callback.find("!ImGui::GetIO().WantCaptureMouse"), callback.find("select_pixel("));
    EXPECT_NE(callback.find("glfwGetWindowSize"), std::string::npos);
    EXPECT_NE(callback.find("glfwGetFramebufferSize"), std::string::npos);
    EXPECT_NE(callback.find("glfwGetCursorPos"), std::string::npos);
    const auto pipeline = Source("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto resize = pipeline.substr(pipeline.find("void RenderPipeline::on_resize("));
    EXPECT_LT(resize.find("m_debug_view_pass->invalidate();"),
              resize.find("m_gbuffer_pass->destroy_gbuffer("));
    const auto scale = SourceSection("src/luminumbra_client/rendering/RenderPipeline.cpp",
                                     "bool RenderPipeline::resize_graphics_targets(",
                                     "bool RenderPipeline::apply_graphics(");
    EXPECT_NE(scale.find("m_debug_view_pass->invalidate();"), std::string::npos);
    const auto framebuffer = input.substr(input.find("void framebuffer_size_callback("));
    EXPECT_LT(framebuffer.find("DebugViewPass::invalidate_selection"),
              framebuffer.find("windowState.resize_pending = true"));
}

TEST_F(DiagnosticViewportGl, ZoomIgnoresCallerWriteMasksAndRestoresRasterState) {
    for (const bool index_zero_enabled : {false, true}) {
        const std::array<GLboolean, 4> mask = {GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE};
        glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
        const std::array<GLenum, 8> capabilities = {GL_DEPTH_TEST,
                                                    GL_BLEND,
                                                    GL_SCISSOR_TEST,
                                                    GL_CULL_FACE,
                                                    GL_RASTERIZER_DISCARD,
                                                    GL_DITHER,
                                                    GL_FRAMEBUFFER_SRGB,
                                                    GL_COLOR_LOGIC_OP};
        const std::array<GLenum, 2> indexed_capabilities = {GL_BLEND, GL_SCISSOR_TEST};
        for (const auto capability : capabilities) {
            glEnable(capability);
        }
        for (const auto capability : indexed_capabilities) {
            glDisablei(capability, index_zero_enabled ? 1U : 0U);
        }
        std::array<GLfloat, 4> viewport = {0.25f, 1.5f, 8.5f, 7.25f};
        std::array<GLfloat, 4> other_viewport = {2.5f, 3.25f, 6.5f, 5.75f};
        glViewportIndexedf(0, viewport[0], viewport[1], viewport[2], viewport[3]);
        glViewportIndexedf(
            1, other_viewport[0], other_viewport[1], other_viewport[2], other_viewport[3]);
        glGetFloati_v(GL_VIEWPORT, 0, viewport.data());
        glGetFloati_v(GL_VIEWPORT, 1, other_viewport.data());
        glScissor(0, 0, 0, 0);
        glLogicOp(GL_XOR);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        InspectorReadbacks readbacks;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        const auto& control = Pass::controls();
        ASSERT_FALSE(control.probe_json.empty()) << control.result;
        ASSERT_TRUE(control.zoom_texture);
        glBindTexture(GL_TEXTURE_2D, InspectorImage::resolve(control.zoom_texture));
        std::array<std::array<unsigned char, 4>, 81> texels{};
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        EXPECT_EQ(texels[40], (std::array<unsigned char, 4>{64, 128, 255, 255}));
        std::array<GLboolean, 4> restored_mask{};
        glGetBooleani_v(GL_COLOR_WRITEMASK, 0, restored_mask.data());
        EXPECT_EQ(restored_mask, mask);
        for (const auto capability : capabilities) {
            const bool indexed = capability == GL_BLEND || capability == GL_SCISSOR_TEST;
            EXPECT_EQ(glIsEnabled(capability), indexed && !index_zero_enabled ? GL_FALSE : GL_TRUE);
        }
        for (const auto capability : indexed_capabilities) {
            EXPECT_EQ(glIsEnabledi(capability, 1), index_zero_enabled ? GL_FALSE : GL_TRUE);
        }
        std::array<GLfloat, 4> restored_viewport{};
        glGetFloati_v(GL_VIEWPORT, 0, restored_viewport.data());
        EXPECT_EQ(restored_viewport, viewport);
        glGetFloati_v(GL_VIEWPORT, 1, restored_viewport.data());
        EXPECT_EQ(restored_viewport, other_viewport);
        std::array<GLint, 2> polygon{};
        glGetIntegerv(GL_POLYGON_MODE, polygon.data());
        EXPECT_EQ(polygon[0], GL_LINE);
        EXPECT_EQ(polygon[1], GL_LINE);
        EXPECT_EQ(readbacks.count, 1U);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
}

TEST_F(DiagnosticViewportGl, RefusedFreezeReleasesTheRequestAndAllowsANewLiveInspection) {
    InspectorReadbacks readbacks;
    auto& control = Pass::controls();
    control.frozen = true;
    Pass::request_inspection(control);
    control.refresh = true;
    auto frame = pass_.begin_frame(ctx_);
    ASSERT_TRUE(frame);
    ASSERT_NE(GBufferDiagnosticCapture::Current(), nullptr);
    GBufferDiagnosticCapture::Current()->abort();
    Pass::end_frame(frame, ctx_);
    EXPECT_FALSE(control.frozen);
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_FALSE(control.refresh);
    EXPECT_FALSE(control.image_texture);
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_TRUE(control.probe_json.empty());
    EXPECT_EQ(readbacks.count, 0U);
    EXPECT_NE(control.status.find("Snapshot refused"), std::string::npos);
    Pass::request_inspection(control);
    EXPECT_TRUE(control.refresh);
    capture(true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_FALSE(control.probe_json.empty());
    EXPECT_EQ(readbacks.count, 1U);
}

namespace {
// Every texture name that currently exists in the context; deletion shows up as a missing name.
std::vector<GLuint> LiveTextures() {
    std::vector<GLuint> names;
    for (GLuint name = 1; name < 4096; ++name) {
        if (glIsTexture(name) == GL_TRUE) {
            names.push_back(name);
        }
    }
    return names;
}
} // namespace

TEST_F(DiagnosticViewportGl, FrozenInspectionKeepsFrozenSourcesWhenAnOverlayIsSelected) {
    auto& control = Pass::controls();
    control.frozen = true;
    capture(false);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control.frozen);
    ASSERT_TRUE(control.image_texture);
    // The overlay is a live lighting term; the frozen probe must still read the frozen frame.
    control.view = Pass::DirectSun;
    ASSERT_EQ(pass_.mode(), Pass::DirectSun);
    paint_live(192, 31, 0.75f);
    control.x = 2;
    control.y = 3;
    Pass::request_inspection(control);
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    ASSERT_FALSE(control.probe_json.empty()) << control.result;
    const auto probe = nlohmann::json::parse(control.probe_json);
    EXPECT_EQ(probe.at("x"), 2);
    EXPECT_EQ(probe.at("y"), 3);
    EXPECT_NEAR(probe.at("albedo_linear")[0].get<float>(), 64.0f / 255, 1e-6f);
    EXPECT_EQ(probe.at("material"), 17);
    EXPECT_EQ(probe.at("depth_hardware"), 0.25);
    const auto result = nlohmann::json::parse(control.result);
    ASSERT_TRUE(result.at("record").is_object()) << control.result;
    EXPECT_EQ(result.at("record").at("mesh").at("path"), "res/models/rock.obj");
    EXPECT_EQ(result.at("frame"), 123);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticViewportGl, FailedZoomTargetKeepsTheSampleBufferSoFrozenInspectionRecovers) {
    auto& control = Pass::controls();
    control.frozen = true;
    capture(false);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control.frozen);
    InspectorReadbacks readbacks;
    {
        // The first inspection allocates the 9 x 9 zoom target; refuse that one allocation.
        RefuseInspectorImageStorage storage;
        Pass::request_inspection(control);
        EXPECT_FALSE(pass_.begin_frame(ctx_));
        ASSERT_TRUE(storage.refused);
    }
    while (glGetError() != GL_NO_ERROR) {}
    EXPECT_EQ(control.result, "Inspector target unavailable");
    EXPECT_TRUE(control.probe_json.empty());
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_EQ(readbacks.count, 0U);
    // The snapshot is still frozen and ready, so the next request must succeed on its own.
    EXPECT_TRUE(control.frozen);
    Pass::request_inspection(control);
    EXPECT_FALSE(pass_.begin_frame(ctx_));
    EXPECT_FALSE(control.probe_json.empty()) << control.result;
    EXPECT_TRUE(control.zoom_texture);
    EXPECT_EQ(readbacks.count, 1U);
    const auto result = nlohmann::json::parse(control.result);
    EXPECT_EQ(result.at("record").at("mesh").at("path"), "res/models/rock.obj");
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

namespace {
class DiagnosticViewportCloseGl : public DiagnosticViewportGl {
protected:
    void close_while_frozen(bool through_widget) {
        auto& control = Pass::controls();
        control.frozen = true;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(control.frozen);
        const auto image = InspectorImage::resolve(control.image_texture);
        ASSERT_NE(image, 0U);
        ASSERT_EQ(glIsTexture(image), GL_TRUE);
        const auto before = LiveTextures();
        if (through_widget) {
            Pass::close_inspector(control);
            // The UI half is immediate: nothing frozen or borrowed stays on screen.
            EXPECT_FALSE(control.frozen);
            EXPECT_FALSE(control.image_texture);
            EXPECT_FALSE(control.zoom_texture);
            EXPECT_TRUE(control.probe_json.empty());
        } else {
            // Any other caller that only clears the flag gets the same result from the pass.
            control.inspector_open = false;
        }
        EXPECT_FALSE(pass_.begin_frame(ctx_));
        EXPECT_FALSE(control.frozen);
        EXPECT_FALSE(control.image_texture);
        EXPECT_FALSE(control.zoom_texture);
        EXPECT_EQ(glIsTexture(image), GL_FALSE);
        // All three retained AOV copies are gone, not only the one the UI borrowed.
        const auto after = LiveTextures();
        EXPECT_EQ(before.size() - after.size(), 3U);
        // A new live inspection after reopening captures a fresh frame and works again.
        control.inspector_open = true;
        control.x = 4;
        control.y = 4;
        InspectorReadbacks readbacks;
        capture(true);
        ASSERT_FALSE(HasFatalFailure());
        EXPECT_FALSE(control.probe_json.empty()) << control.result;
        EXPECT_TRUE(control.image_texture);
        EXPECT_FALSE(control.frozen);
        EXPECT_EQ(readbacks.count, 1U);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    }
};
} // namespace

TEST_F(DiagnosticViewportCloseGl, ClosingTheInspectorWidgetWhileFrozenReleasesTheRetainedFrame) {
    close_while_frozen(true);
}

TEST_F(DiagnosticViewportCloseGl, ClosingTheInspectorFlagWhileFrozenReleasesTheRetainedFrame) {
    close_while_frozen(false);
}

TEST(DiagnosticInspector, WidgetAndPanelHidingShareThePassOwnedInspectorClosePath) {
    const auto widget = Source("src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp");
    EXPECT_NE(widget.find("Pass::close_inspector(control);"), std::string::npos);
    EXPECT_EQ(widget.find("control.zoom_texture = 0;"), std::string::npos);
    const auto begin = SourceSection("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
                                     "std::shared_ptr<DebugView::Frame> DebugView::begin_frame(",
                                     "void DebugView::end_frame(");
    EXPECT_NE(begin.find("m_snapshot->release_images();"), std::string::npos);
    EXPECT_LT(begin.find("m_snapshot->release_images();"),
              begin.find("if (Pass::geometry_requested())"));
    Pass::Controls control;
    control.enabled = true;
    control.inspector_open = true;
    control.armed = true;
    control.frozen = true;
    control.inspect_requested = true;
    InspectorImage image;
    InspectorImage zoom;
    control.image_texture = image.publish(5);
    control.zoom_texture = zoom.publish(6);
    control.probe_json = "{}";
    control.result = "frozen";
    Pass::close_inspector(control);
    EXPECT_TRUE(control.enabled);
    EXPECT_FALSE(control.inspector_open);
    EXPECT_FALSE(control.armed);
    EXPECT_FALSE(control.frozen);
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_FALSE(control.image_texture);
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_TRUE(control.probe_json.empty());
    EXPECT_TRUE(control.result.empty());
}

template<typename Capture>
void VerifyPackedIdentityMetadata(const DiagnosticId& expected_id, Capture& capture) {
    glActiveTexture(GL_TEXTURE5);
    const auto metadata =
        Luminumbra::TestSupport::DiagnosticScene::state(GL_TEXTURE_BINDING_BUFFER);
    ASSERT_GT(metadata, 0);
    GLint buffer = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_BUFFER, 0, GL_TEXTURE_BUFFER_DATA_STORE_BINDING, &buffer);
    ASSERT_GT(buffer, 0);
    std::array<DiagnosticId, 4> records{};
    glGetNamedBufferSubData(static_cast<GLuint>(buffer), 0, sizeof(records), records.data());
    EXPECT_EQ(records[0], DiagnosticId{});
    EXPECT_EQ(records[1], DiagnosticId{});
    EXPECT_EQ(records[2], expected_id);
    EXPECT_EQ(
        records[3][0],
        Pass::hash_id(Pass::hash_id(Pass::hash_id(1U) ^ static_cast<std::uint32_t>(-3)) ^ 5U));
    EXPECT_EQ(records[3][1], static_cast<std::uint32_t>(Pass::ProducerKind::Static));
    EXPECT_EQ(records[3][2], static_cast<std::uint32_t>(DiagnosticProvenance::Mesh));
    capture.plane("metadata", 4, 1, "RGBA32UI", sizeof(records), std::as_bytes(std::span(records)));
}

TEST(RhiMigration, InspectorSnapshotAndZoom) {
    using Luminumbra::TestSupport::DiagnosticScene;
    luminumbra_shieldrt::HiddenGlContext context("Retained inspector");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid());
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, 9, 9);
    ASSERT_NE(RenderProbe::Framebuffer(gb), 0u);
    RenderContext ctx;
    ctx.registry = &resources;
    ctx.internal_width = ctx.internal_height = 9;
    ctx.screen_width = ctx.screen_height = 18;
    ctx.frame_index = 42;
    ctx.gbuffer_position = gb.position();
    ctx.gbuffer_normal = gb.normal();
    ctx.gbuffer_albedo = gb.albedo();
    ctx.fullscreen.sampled_depth = gb.depth();
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    auto& control = Pass::controls();
    control = {};
    control.enabled = control.inspector_open = control.armed = true;
    control.view = Pass::DrawId;
    control.x = control.y = 4;
    Pass::request_inspection(control);
    InspectorReadbacks reads;
    auto frame = pass.begin_frame(ctx);
    ASSERT_TRUE(frame);
    auto* producer = GBufferDiagnosticCapture::Current();
    ASSERT_NE(producer, nullptr);
    ASSERT_TRUE(producer->attach(gb, {9, 9}));
    auto* variant = producer->variant(scene.shader.get(), false);
    ASSERT_NE(variant, nullptr);
    ASSERT_NE(variant, scene.shader.get());
    producer->write(*variant,
                    {.mesh_path = "models/stone.lmesh",
                     .shader_variant = "instanced_static_mesh",
                     .chunk = {1, -3, 5},
                     .lod = 2,
                     .provenance = DiagnosticProvenance::Mesh});
    scene.draw(RenderProbe::Framebuffer(gb), 9, 9, *variant);
    producer->detach();
    ASSERT_TRUE(producer->complete());
    Pass::end_frame(frame, ctx);
    ASSERT_EQ(reads.count, 1u);
    ASSERT_EQ(reads.synchronized, 1u);
    EXPECT_EQ(reads.bytes, 48);
    EXPECT_EQ(reads.pixel.id, (DiagnosticId{1, 1, 2, 257}));
    EXPECT_EQ(reads.pixel.normal_depth[3], 0.375f);
    EXPECT_EQ(reads.pixel.albedo[3], 6);
    ASSERT_TRUE(control.image_texture);
    ASSERT_TRUE(control.zoom_texture);
    const auto snapshot = control.image_texture;
    const auto first_zoom = control.zoom_texture;
    const auto check_record = [&](const std::string& label) {
        ASSERT_FALSE(control.probe_json.empty()) << control.result;
        EXPECT_EQ(control.probe_json, Pass::pixel_json({9, 9}, control.x, control.y, reads.pixel));
        const auto result = nlohmann::json::parse(control.result);
        EXPECT_EQ(result.at("frame"), 42);
        EXPECT_EQ(result.at("probe"), nlohmann::json::parse(control.probe_json));
        EXPECT_EQ(result.at("record").at("mesh").at("path"), "models/stone.lmesh");
        EXPECT_EQ(result.at("record").at("draw").at("chunk"), (std::array<int, 3>{1, -3, 5}));
        EXPECT_EQ(result.at("identity_supported"), true);
        scene.capture.plane(label,
                            1,
                            1,
                            "InspectorPixel",
                            sizeof(reads.pixel),
                            std::as_bytes(std::span(&reads.pixel, 1)));
    };
    check_record("centre");
    using Color = std::array<unsigned char, 4>;
    const auto image = [&](const Rhi::InspectorImageView& view, const std::string& label) {
        std::array<Color, 81> pixels{};
        const auto name = InspectorImage::resolve(view);
        EXPECT_NE(name, 0u);
        glGetTextureImage(name, 0, GL_RGBA, GL_UNSIGNED_BYTE, sizeof(pixels), pixels.data());
        scene.capture.plane(
            label, 9, 9, "RGBA8", 9 * sizeof(Color), std::as_bytes(std::span(pixels)));
        return pixels;
    };
    const auto frozen = image(snapshot, "snapshot");
    EXPECT_EQ(image(first_zoom, "zoom"), frozen);
    EXPECT_NE(frozen.front(), frozen.back());
    // Read the actual identity shader's two packed metadata texels and its zero entry.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    pass.execute(ctx);
    VerifyPackedIdentityMetadata(reads.pixel.id, scene.capture);

    control.frozen = true;
    ++ctx.frame_index;
    glClearTexImage(RenderProbe::Name(gb, gb.albedo()), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glClearTexImage(RenderProbe::DepthImage(gb), 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    ASSERT_TRUE(Pass::select_pixel(control, 0, 0, {18, 18, {18, 18}, 0, 0, 18, 18}));
    EXPECT_FALSE(control.zoom_texture);
    EXPECT_FALSE(pass.begin_frame(ctx));
    EXPECT_FALSE(first_zoom);
    ASSERT_EQ(reads.count, 2u);
    EXPECT_EQ(reads.synchronized, 2u);
    EXPECT_EQ(reads.bytes, 96);
    EXPECT_EQ(reads.pixel.normal_depth[3], 0.5f);
    EXPECT_EQ(reads.pixel.albedo[3], 200);
    EXPECT_EQ(reads.pixel.albedo[2], 1);
    check_record("corner");
    EXPECT_EQ(image(snapshot, "retained"), frozen);
    const auto corner = image(control.zoom_texture, "corner_zoom");
    for (std::size_t y = 0; y < 9; ++y) {
        for (std::size_t x = 0; x < 9; ++x) {
            const auto column = x < 4 ? 0 : x - 4;
            const auto row = y < 4 ? 4 + y : 8;
            EXPECT_EQ(corner[y * 9 + x], frozen[row * 9 + column]);
        }
    }
    const auto last_zoom = control.zoom_texture;
    Pass::request_inspection(control);
    ++ctx.internal_width;
    EXPECT_FALSE(pass.begin_frame(ctx));
    EXPECT_FALSE(snapshot);
    EXPECT_FALSE(last_zoom);
    EXPECT_FALSE(control.frozen);
    EXPECT_FALSE(control.inspect_requested);
    EXPECT_TRUE(control.probe_json.empty());
    EXPECT_TRUE(control.result.empty());
    EXPECT_EQ(control.x, -1);
    EXPECT_EQ(control.y, -1);
    EXPECT_EQ(reads.count, 2u);
    EXPECT_EQ(reads.draws, 4u);
    pass.destroy_buffers();
    control = {};
    DestroyGBufferTargets(gb, resources);
    scene.capture.finish(reads.draws, 0, "resized-selection-cleared", glGetError());
}
