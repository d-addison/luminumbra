#pragma once

#include "../performance/shieldrt_gl_harness.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderContext.h"
#include "rhi_migration_capture.h"

#include <array>
#include <vector>

namespace Luminumbra::TestSupport {

struct MigrationGBuffer {
    using Id = Rendering::DiagnosticId;
    using Color = std::array<u8, 4>;
    using Pair = std::array<u16, 2>;
    using Position = std::array<u16, 3>;
    struct Pixels {
        std::vector<Position> position;
        std::vector<Color> normal, albedo;
        std::vector<Pair> material, motion;
        std::vector<float> depth;
        std::vector<Id> surface, forward;
        bool operator==(const Pixels&) const = default;
    };

    MigrationCapture& capture;
    Rendering::RenderResourceRegistry registry;
    Rendering::GBuffer target;
    Rendering::RenderContext ctx;
    Rendering::Camera camera;
    Rendering::DiagnosticTargets surface, forward;
    Rendering::DiagnosticDrawTable table;
    std::optional<Rendering::GBufferDiagnosticCapture> frame;
    const unsigned w, h;
    const std::string prefix;
    static constexpr Color base{12, 23, 34, 45};
    static constexpr std::array<GLenum, 4> buffers{
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};

    MigrationGBuffer(MigrationCapture& output, bool ladder)
        : capture(output)
        , w(ladder ? 12u : 24u)
        , h(ladder ? 8u : 16u)
        , prefix(ladder ? "ladder_" : "legacy_") {
        Rendering::CreateGBufferTargets(target, registry, w, h);
        camera.Zoom = 90;
        camera.Front = {0, 0, -1};
        camera.SelectFarWorldPlane(ladder ? Rendering::FarWorldMode::Ladder
                                          : Rendering::FarWorldMode::Legacy);
        ctx.camera = &camera;
        ctx.screen_width = 24;
        ctx.screen_height = 16;
        ctx.internal_width = w;
        ctx.internal_height = h;
        ctx.registry = &registry;
        ctx.gbuffer_fbo = target.target;
        ctx.time_seconds = 1.25f;
        ctx.set_gbuffer_depth_contract(ladder,
                                       camera.GetProjectionMatrix(24, 16),
                                       ladder ? glm::vec2(.025f, -.03f) : glm::vec2(0));
        ctx.gbuffer_position = target.position();
        ctx.fullscreen.sampled_depth = target.depth();
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        glViewport(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        glDisable(GL_CULL_FACE);
        glDepthFunc(GL_GREATER);
    }
    ~MigrationGBuffer() {
        frame.reset();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        Rendering::DestroyGBufferTargets(target, registry);
    }

    // Seed a real deferred identity before the continuation. A forward writer
    // has a separate plane, even if it contributes over the same surface.
    void reset(bool decal, bool diagnostics = true) {
        glUseProgram(0);
        frame.reset();
        table.clear();
        glActiveTexture(GL_TEXTURE4);
        glDrawBuffers(4, buffers.data());
        glDepthMask(GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        const std::array<float, 4> ground{1, 2, -4, .5f};
        const float depth = .025f;
        glClearTexImage(
            RenderProbe::Name(target, target.position()), 0, GL_RGB, GL_FLOAT, ground.data());
        glClearTexImage(
            RenderProbe::Name(target, target.normal()), 0, GL_RGBA, GL_UNSIGNED_BYTE, base.data());
        glClearTexImage(
            RenderProbe::Name(target, target.albedo()), 0, GL_RGBA, GL_UNSIGNED_BYTE, base.data());
        glClearTexImage(
            RenderProbe::Name(target, target.material()), 0, GL_RG, GL_FLOAT, ground.data());
        glClearTexImage(
            RenderProbe::Name(target, target.motion()), 0, GL_RG, GL_FLOAT, ground.data());
        glClearTexImage(RenderProbe::DepthImage(target), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        if (diagnostics) {
            frame.emplace(surface, table, &forward);
            ASSERT_TRUE(frame->attach(target, {w, h}));
            Id terrain{};
            ASSERT_TRUE(table.submit({.mesh_path = {},
                                      .shader_variant = "terrain",
                                      .provenance = Rendering::DiagnosticProvenance::Mesh,
                                      .generated_mesh = "terrain/fixture"},
                                     terrain));
            glClearTexImage(surface.texture(), 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, terrain.data());
            frame->detach();
            if (decal) {
                ASSERT_TRUE(frame->attach_forward(RenderProbe::Framebuffer(target),
                                                  RenderProbe::Name(target, target.position()),
                                                  {w, h}));
                frame->detach();
            }
        }
        if (decal) {
            glDrawBuffers(1, &buffers[2]);
            glDepthMask(GL_FALSE);
            glDisable(GL_DEPTH_TEST);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        }
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }

    template<class T>
    std::vector<T> read(GLuint image, GLenum format, GLenum type) const {
        std::vector<T> result(w * h);
        glGetTextureImage(
            image, 0, format, type, static_cast<GLsizei>(result.size() * sizeof(T)), result.data());
        return result;
    }

    Pixels read_pixels() const {
        Pixels p{};
        p.position =
            read<Position>(RenderProbe::Name(target, target.position()), GL_RGB, GL_HALF_FLOAT);
        p.normal =
            read<Color>(RenderProbe::Name(target, target.normal()), GL_RGBA, GL_UNSIGNED_BYTE);
        p.albedo =
            read<Color>(RenderProbe::Name(target, target.albedo()), GL_RGBA, GL_UNSIGNED_BYTE);
        p.material = read<Pair>(RenderProbe::Name(target, target.material()), GL_RG, GL_HALF_FLOAT);
        p.motion = read<Pair>(RenderProbe::Name(target, target.motion()), GL_RG, GL_HALF_FLOAT);
        p.depth = read<float>(RenderProbe::DepthImage(target), GL_DEPTH_COMPONENT, GL_FLOAT);
        if (frame) {
            p.surface = read<Id>(surface.texture(), GL_RGBA_INTEGER, GL_UNSIGNED_INT);
            if (forward.texture())
                p.forward = read<Id>(forward.texture(), GL_RGBA_INTEGER, GL_UNSIGNED_INT);
        }
        return p;
    }

    void record(const std::string& label, const Pixels& p) const {
        const auto plane = [&]<class T>(const std::string& name,
                                        const char* format,
                                        const std::vector<T>& pixels) {
            capture.plane(prefix + label + "_" + name,
                          w,
                          h,
                          format,
                          w * sizeof(T),
                          std::as_bytes(std::span(pixels)));
        };
        plane("position", "RGB16F", p.position);
        plane("normal", "RGBA8", p.normal);
        plane("albedo", "RGBA8", p.albedo);
        plane("material", "RG16F", p.material);
        plane("motion", "RG16F", p.motion);
        plane("depth", "D32F", p.depth);
        if (frame) {
            EXPECT_TRUE(frame->complete());
            plane("ids", "RGBA32UI", p.surface);
            if (!p.forward.empty())
                plane("forward", "RGBA32UI", p.forward);
        }
    }

    static GLint state(GLenum name) {
        GLint value = -1;
        glGetIntegerv(name, &value);
        return value;
    }

    template<class Draw>
    void submit(bool decal, unsigned primitives, unsigned& draws, const Draw& draw) const {
        GLuint query = 0, actual = 0;
        glGenQueries(1, &query);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        draw();
        glEndQuery(GL_PRIMITIVES_GENERATED);
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &actual);
        glDeleteQueries(1, &query);
        EXPECT_EQ(actual, primitives);
        if (actual)
            ++draws;
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING),
                  static_cast<GLint>(RenderProbe::Framebuffer(target)));
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), decal ? GL_FALSE : GL_TRUE);
        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), !decal);
        EXPECT_EQ(glIsEnabled(GL_BLEND), decal);
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), decal && primitives ? GL_TEXTURE2 : GL_TEXTURE4);
        EXPECT_EQ(state(GL_CURRENT_PROGRAM) != 0, primitives != 0);
        for (unsigned i = 0; i < 7; ++i) {
            const auto selected = decal ? (i == 0 ? GL_COLOR_ATTACHMENT2 : GL_NONE)
                                        : (i < 4 ? GL_COLOR_ATTACHMENT0 + i : GL_NONE);
            EXPECT_EQ(static_cast<GLenum>(state(GL_DRAW_BUFFER0 + i)), selected);
        }
        if (decal) {
            EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_SRC_ALPHA);
            EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ONE);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
};

} // namespace Luminumbra::TestSupport
