#include "../performance/shieldrt_gl_harness.h"
#include "pass_resource_probe.h"
#include "rendering/Shader.h"
#include "rendering/passes/ShadowPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/Replay.h"
#include "rhi_migration_capture.h"
#include "rhi_program_probe.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
using Mask = ShadowCascadeSchedule::Mask;
using Pixel = std::array<GLubyte, 4>;
constexpr Pixel white{255, 255, 255, 255};
constexpr Mask all{true, true, true, true};

GLint value(GLenum key) {
    GLint result = 0;
    glGetIntegerv(key, &result);
    return result;
}

unsigned layer(GLenum point) {
    GLint result = -1;
    glGetFramebufferAttachmentParameteriv(
        GL_FRAMEBUFFER, point, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER, &result);
    return static_cast<unsigned>(result);
}

void expect_depth(bool writable) {
    EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_EQ(value(GL_DEPTH_WRITEMASK), writable);
    EXPECT_EQ(value(GL_DEPTH_FUNC), GL_LESS);
    EXPECT_EQ(value(GL_CLIP_ORIGIN), GL_LOWER_LEFT);
    EXPECT_EQ(value(GL_CLIP_DEPTH_MODE), GL_NEGATIVE_ONE_TO_ONE);
    GLdouble clear = 0;
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
    EXPECT_EQ(clear, 1.0);
}

// Observe clears independently of pixel contents. Even clearing a white layer
// twice, or clearing the previous attachment before selecting a layer, is wrong.
struct Trace {
    static inline PFNGLCLEARPROC clear;
    static inline PFNGLDRAWARRAYSPROC draw;
    static inline PFNGLGETUNIFORMLOCATIONPROC lookup;
    static inline unsigned draws, queries;
    static inline std::string events;
    static void APIENTRY reset(GLbitfield bits) {
        const bool depth = bits == GL_DEPTH_BUFFER_BIT;
        const auto i = layer(GL_DEPTH_ATTACHMENT);
        expect_depth(depth);
        if (!depth) {
            EXPECT_EQ(bits, GL_COLOR_BUFFER_BIT);
            EXPECT_EQ(layer(GL_COLOR_ATTACHMENT0), i);
            EXPECT_FALSE(glIsEnabled(GL_BLEND));
        }
        events += (depth ? "D" : "T") + std::to_string(i);
        clear(bits);
    }
    static void APIENTRY submit(GLenum mode, GLint first, GLsizei count) {
        if (glIsEnabled(GL_BLEND)) {
            expect_depth(false);
            EXPECT_EQ(value(GL_BLEND_SRC_RGB), GL_DST_COLOR);
            EXPECT_EQ(value(GL_BLEND_DST_RGB), GL_ZERO);
            EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
            events += "P" + std::to_string(layer(GL_COLOR_ATTACHMENT0));
        }
        ++draws;
        draw(mode, first, count);
    }
    static GLint APIENTRY location(GLuint program, const char* name) {
        ++queries;
        return lookup(program, name);
    }
    Trace() {
        draws = queries = 0;
        events.clear();
        clear = std::exchange(glClear, reset);
        draw = std::exchange(glDrawArrays, submit);
        lookup = std::exchange(glGetUniformLocation, location);
    }
    ~Trace() {
        glClear = clear;
        glDrawArrays = draw;
        glGetUniformLocation = lookup;
    }
};

struct Quad {
    GLuint vao = 0, buffer = 0, alpha = 0;
    Quad() {
        // Clockwise terrain survives front-face culling. Reuse the position
        // plane for glass, and the UVs and constant model columns for leaves.
        constexpr auto vertices = std::to_array<float>({
            -1, -1, 0, 0, 0, -1, 1, 0, 0, 1, 1, 1,  0, 1, 1,
            -1, -1, 0, 0, 0, 1,  1, 0, 1, 1, 1, -1, 0, 1, 0,
        });
        glCreateVertexArrays(1, &vao);
        glCreateBuffers(1, &buffer);
        glNamedBufferStorage(buffer, sizeof(vertices), vertices.data(), 0);
        glVertexArrayVertexBuffer(vao, 0, buffer, 0, 5 * sizeof(float));
        glVertexArrayAttribFormat(vao, 0, 3, GL_FLOAT, GL_FALSE, 0);
        glEnableVertexArrayAttrib(vao, 0);
        glVertexArrayAttribBinding(vao, 2, 0);
        glVertexArrayAttribFormat(vao, 2, 2, GL_FLOAT, GL_FALSE, 3 * sizeof(float));
        glEnableVertexArrayAttrib(vao, 2);
        const std::array<Pixel, 2> texels{white, Pixel{}};
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &alpha);
        glTextureStorage3D(alpha, 1, GL_RGBA8, 2, 1, 1);
        glTextureSubImage3D(alpha, 0, 0, 0, 0, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        glTextureParameteri(alpha, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(alpha, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTextureUnit(3, alpha);
    }
    void submit() const {
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glBindVertexArray(0);
    }
    ~Quad() {
        glDeleteTextures(1, &alpha);
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(1, &buffer);
    }
};

struct Image {
    std::vector<float> depth;
    std::vector<Pixel> tint;
    glm::mat4 matrix{1};
};

void expect_mask(bool partial) {
    std::array<GLboolean, 4> mask{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask.data());
    const GLboolean enabled = partial ? GL_FALSE : GL_TRUE;
    EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_TRUE, enabled, GL_TRUE, enabled}));
}

struct Scene {
    MigrationCapture& capture;
    bool external;
    RenderResourceRegistry registry;
    ShadowPass pass;
    ShadowPassInput input;
    RenderContext ctx;
    Quad quad;
    std::array<Image, ShadowMap::CASCADE_COUNT> prior;
    std::vector<GlassPaneItem> glass{2};
    unsigned draws = 0;
    std::string order;

    Scene(MigrationCapture& out, bool query)
        : capture(out)
        , external(query) {
        ctx.registry = &registry;
        ctx.far_world_ladder = external;
        pass.shadow_map().resolution = 16;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.set_tree_casters_enabled(true);
        pass.set_cascade_update_intervals({1, 2, 4, 4});
        input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
        input.pane = Rhi::Gl::Resources::import_geometry(registry, "shadow_quad", quad.vao);
        glass[0].tint = {.5f, .25f, 1.f};
        glass[1].tint = {.5f, 1.f, .5f};
        glass[1].thickness = 2;
        glass[1].model[0].x = .5f;
        glass[1].model[3] = {.5f, 0, .5f, 1};
        input.submit_terrain = [&](const glm::vec4(&planes)[6]) {
            const auto i = layer(GL_DEPTH_ATTACHMENT);
            Trace::events += "G" + std::to_string(i);
            EXPECT_EQ(static_cast<GLuint>(value(GL_CURRENT_PROGRAM)),
                      RenderProbe::Program(pass.shader()->handle()));
            EXPECT_EQ(value(GL_CULL_FACE_MODE), GL_FRONT);
            EXPECT_EQ(glIsEnabled(GL_CULL_FACE), !external);
            EXPECT_EQ(Rhi::debug_group_depth(), external ? 1 : 0);
            EXPECT_FLOAT_EQ(planes[4].w, 1 + input.light_space_matrices.at(i)[3].z);
            glVertexAttrib3f(3, -1.5f, 0, -.5f);
            quad.submit();
            return TerrainSubmitStats{1, 1, 6};
        };
        pass.set_tree_caster_draw([&](Shader& caster, int i) {
            Trace::events += "L" + std::to_string(i);
            EXPECT_EQ(static_cast<GLuint>(value(GL_CURRENT_PROGRAM)),
                      RenderProbe::Program(caster.handle()));
            EXPECT_EQ(static_cast<int>(layer(GL_DEPTH_ATTACHMENT)), i);
            caster.setInt("u_alphaTest", input.frame_index == 0 ? 2 : 3);
            caster.setInt("u_albedoLayer", 0);
            glDisable(GL_CULL_FACE);
            glVertexAttrib4f(3, .5f, 0, 0, 0);
            glVertexAttrib4f(4, 0, .5f, 0, 0);
            glVertexAttrib4f(5, 0, 0, 1, 0);
            glVertexAttrib4f(6, 0, 0, -.25f, 1);
            quad.submit();
        });
    }
    ~Scene() {
        glUseProgram(0);
        pass.destroy_shadow_map(registry);
    }

    void allocate(bool resize) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(1, 1, 1, 1);
        glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
        if (resize) {
            ASSERT_TRUE(pass.set_resolution(registry, 1024));
        } else {
            ASSERT_TRUE(pass.init_shadow_map(registry));
        }
        expect_mask(true);
        EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
        glDisable(GL_SCISSOR_TEST);
        const auto size = pass.shadow_map().resolution;
        std::vector<Pixel> initial(size * size * ShadowMap::CASCADE_COUNT);
        glGetTextureImage(RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.tint),
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(initial.size() * sizeof(Pixel)),
                          initial.data());
        EXPECT_TRUE(std::ranges::all_of(initial, [](Pixel p) { return p == white; }));
        const float stale = .0625f;
        glClearTexImage(RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth),
                        0,
                        GL_DEPTH_COMPONENT,
                        GL_FLOAT,
                        &stale);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    void check_layer(unsigned i, const std::string& label, bool active, bool partial) {
        SCOPED_TRACE(label);
        const auto& map = pass.shadow_map();
        const auto size = map.resolution;
        const auto side = static_cast<GLsizei>(size);
        Image image;
        image.matrix = map.light_space_matrices.at(i);
        const auto read = [&](GLuint name,
                              GLenum format,
                              GLenum type,
                              const char* suffix,
                              const char* storage,
                              auto& pixels) {
            pixels.resize(size * size);
            const auto bytes = std::as_bytes(std::span(pixels));
            glGetTextureSubImage(name,
                                 0,
                                 0,
                                 0,
                                 static_cast<GLint>(i),
                                 side,
                                 side,
                                 1,
                                 format,
                                 type,
                                 static_cast<GLsizei>(bytes.size()),
                                 pixels.data());
            capture.plane(label + suffix, size, size, storage, bytes.size() / size, bytes, i);
        };
        read(RenderProbe::Name(map, map.targets.depth),
             GL_DEPTH_COMPONENT,
             GL_FLOAT,
             "_depth",
             "D32F",
             image.depth);
        read(RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.tint),
             GL_RGBA,
             GL_UNSIGNED_BYTE,
             "_tint",
             "RGBA8",
             image.tint);
        capture.plane(label + "_matrix",
                      4,
                      4,
                      "R32F",
                      sizeof(glm::vec4),
                      std::as_bytes(std::span(&image.matrix, 1)),
                      i);
        if (!active) {
            EXPECT_TRUE(prior[i].depth == image.depth) << "unscheduled depth layer changed";
            EXPECT_EQ(prior[i].matrix, image.matrix);
            if (input.glass_items) {
                EXPECT_TRUE(prior[i].tint == image.tint) << "unscheduled tint layer changed";
            }
        } else {
            EXPECT_EQ(image.matrix, input.light_space_matrices[i]);
            const auto offset = .5f * image.matrix[3].z;
            const auto left = size * (size / 2) + size / 8;
            const auto right = left + 3 * size / 4;
            EXPECT_EQ(image.depth[left], .25f + offset);
            EXPECT_EQ(image.depth[right], 1.f);
            EXPECT_EQ(image.tint[left], white); // Both panes are behind terrain.
            EXPECT_EQ(std::ranges::count(image.depth, .0625f), 0);
            if (input.glass_items) {
                // Right half sees both panes. Left sky sees just the first.
                const auto single = image.tint[3 * size / 8];
                EXPECT_NEAR(single[0], glass[0].tint.r * 255, 1);
                EXPECT_NEAR(single[1], partial ? 255 : 64, 1);
                EXPECT_EQ(single[2], 255);
                EXPECT_NEAR(image.tint[right][0], single[0] * .25f, 1);
                EXPECT_NEAR(image.tint[right][1], single[1], 1);
                EXPECT_NEAR(image.tint[right][2], 64, 1);
            }
            const bool casts = i < kTreeCasterCascades && !ctx.frozen_replay;
            const auto leaf = left + size / 4;
            const auto hole = leaf + size / 4;
            EXPECT_EQ(image.depth[leaf], casts ? .375f + offset : 1.f);
            EXPECT_EQ(image.depth[hole], casts && !input.frame_index ? .375f + offset : 1.f);
            if (casts) {
                EXPECT_EQ(image.tint[leaf], white);
                if (!input.frame_index) {
                    EXPECT_EQ(image.depth[size / 4 * size + size / 4], 1.f);
                }
            }
        }
        if (!input.glass_items) {
            EXPECT_TRUE(std::ranges::all_of(image.tint, [](Pixel p) { return p == white; }));
        }
        prior[i] = std::move(image);
    }

    void frame(const std::string& name, Mask due, bool panes, bool partial = false) {
        const auto label = (external ? "external_" : "known_") + name;
        SCOPED_TRACE(label);
        input.glass_items = panes ? &glass : nullptr;
        for (unsigned i = 0; i < due.size(); ++i)
            input.light_space_matrices[i][3].z = static_cast<float>(input.frame_index + i) / 32;
        const auto tint = panes ? due : (pass.tint_dirty() ? all : Mask{});
        glClipControl(external ? GL_UPPER_LEFT : GL_LOWER_LEFT,
                      external ? GL_NEGATIVE_ONE_TO_ONE : GL_ZERO_TO_ONE);
        glClearDepth(external ? .375 : 0);
        glDepthFunc(external ? GL_ALWAYS : GL_GREATER);
        glDepthMask(external ? GL_FALSE : GL_TRUE);
        glCullFace(external ? GL_FRONT_AND_BACK : GL_BACK);
        if (external) {
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
        } else {
            glEnable(GL_DEPTH_TEST);
            glEnable(GL_CULL_FACE);
        }
        glColorMask(GL_TRUE, !partial, GL_TRUE, !partial);
        const auto caller = ShadowPass::CallerState::QueryExternal();
        Trace trace;
        const auto stats =
            external ? pass.execute_external(ctx, input) : pass.execute(ctx, input, caller);
        std::string expected;
        for (unsigned i = 0; i < due.size(); ++i) {
            EXPECT_EQ(stats[i].draws, due[i] ? 1u : 0u);
            EXPECT_EQ(stats[i].indices, due[i] ? 6u : 0u);
            EXPECT_EQ(stats[i].visible_chunks, stats[i].draws);
            if (!due[i])
                continue;
            expected += "D" + std::to_string(i) + "G" + std::to_string(i);
            if (i < kTreeCasterCascades && !ctx.frozen_replay)
                expected += "L" + std::to_string(i);
        }
        for (unsigned i = 0; i < tint.size(); ++i) {
            if (!tint[i])
                continue;
            expected += "T" + std::to_string(i);
            if (panes)
                for (std::size_t p = 0; p < glass.size(); ++p)
                    expected += "P" + std::to_string(i);
        }
        EXPECT_EQ(Trace::events, expected);
        EXPECT_GT(Trace::draws, 0u);
        draws += Trace::draws;
        order += label + "/" + Trace::events + "/";
        if (input.frame_index && name != "reload" && !ctx.frozen_replay) {
            EXPECT_EQ(Trace::queries, 0u);
        } else {
            EXPECT_GT(Trace::queries, 0u);
        }
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        EXPECT_EQ(value(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(value(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(value(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(value(GL_CLIP_ORIGIN), external ? GL_UPPER_LEFT : GL_LOWER_LEFT);
        EXPECT_EQ(value(GL_CLIP_DEPTH_MODE), external ? GL_NEGATIVE_ONE_TO_ONE : GL_ZERO_TO_ONE);
        EXPECT_EQ(value(GL_DEPTH_FUNC), external ? GL_ALWAYS : GL_GREATER);
        EXPECT_EQ(value(GL_DEPTH_WRITEMASK), !external);
        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), !external);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), !external);
        EXPECT_EQ(value(GL_CULL_FACE_MODE), external ? GL_FRONT_AND_BACK : GL_BACK);
        GLdouble clear = 0;
        glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
        EXPECT_EQ(clear, external ? .375 : 0);
        expect_mask(partial);
        EXPECT_EQ(pass.tint_dirty(), panes);
        for (unsigned i = 0; i < due.size(); ++i)
            check_layer(i, label + std::to_string(i), due[i], partial);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        ++input.frame_index;
    }
};

TEST(RhiMigration, CascadeDepthTintRestore) {
    luminumbra_shieldrt::HiddenGlContext context("shadow-cascades");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    unsigned draws = 0;
    std::string order;
    for (const bool external : {false, true}) {
        Scene scene(capture, external);
        ASSERT_TRUE(scene.pass.shader()->IsValid());
        ASSERT_TRUE(scene.pass.caster_shader()->IsValid());
        ASSERT_TRUE(scene.pass.tint_shader()->IsValid());
        ASSERT_NO_FATAL_FAILURE(scene.allocate(false));
        scene.frame("leaf", all, true);
        scene.glass[0].tint.r = .75f;
        scene.frame("cutout", {true, true, false, false}, true);
        scene.frame("empty", {true, false, true, false}, false);
        scene.frame("idle", {true, true, false, true}, false);
        scene.ctx.frozen_replay = true;
        scene.input.force_full_refresh = true;
        {
            auto access = Rhi::make_replay_state();
            ReplayStateGuard guard(*access);
            scene.frame("replay", all, true, true);
        }
        scene.ctx.frozen_replay = false;
        ASSERT_TRUE(scene.pass.shader()->Reload());
        ASSERT_TRUE(scene.pass.caster_shader()->Reload());
        ASSERT_TRUE(scene.pass.tint_shader()->Reload());
        scene.frame("reload", all, true);
        scene.input.force_full_refresh = false;
        ASSERT_NO_FATAL_FAILURE(scene.allocate(true));
        scene.frame("resize", all, true);
        draws += scene.draws;
        order += scene.order;
    }
    capture.finish(draws, 0, order + "restored/fbo0/vao0/no-blend", glGetError());
}
} // namespace
