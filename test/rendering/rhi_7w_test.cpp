#include "../fixtures/TerrainFixtureParams.h"
#include "../performance/shieldrt_gl_harness.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/Shader.h"
#include "rendering/passes/ParticlePass.h"
#include "rendering/passes/WaterfallPass.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;

constexpr unsigned kPage = 65536 / 288;
constexpr unsigned kSites = kPage + 1;
constexpr unsigned kSide = 128;
constexpr unsigned kArea = kSide * kSide;
using Pixel = std::array<std::uint16_t, 4>;

GLint sheet_state(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

// Observe real staging ranges and both the ordinary and aliased capture entry points.
struct SheetProbe {
    static inline PFNGLBUFFERSUBDATAPROC upload;
    static inline PFNGLDRAWARRAYSPROC draw;
    struct Range {
        GLuint buffer;
        GLintptr offset;
        GLsizeiptr bytes;
        bool operator==(const Range&) const = default;
    };
    static inline std::vector<Range> writes, draws;
    static inline unsigned total;
    static inline GLuint target;

    static void APIENTRY store(GLenum binding, GLintptr offset, GLsizeiptr size, const void* data) {
        if (binding == GL_ARRAY_BUFFER)
            writes.push_back(
                {static_cast<GLuint>(sheet_state(GL_ARRAY_BUFFER_BINDING)), offset, size});
        upload(binding, offset, size, data);
    }
    static void APIENTRY submit(GLenum mode, GLint first, GLsizei count) {
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_EQ(sheet_state(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(target));
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(sheet_state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_FALSE(sheet_state(GL_DEPTH_WRITEMASK));
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(sheet_state(GL_BLEND_SRC_RGB), GL_SRC_ALPHA);
        EXPECT_EQ(sheet_state(GL_BLEND_DST_RGB), GL_ONE_MINUS_SRC_ALPHA);
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_TRUE(glIsEnabled(GL_POLYGON_OFFSET_FILL));
        EXPECT_EQ(sheet_state(GL_POLYGON_OFFSET_FACTOR), 1);
        EXPECT_EQ(sheet_state(GL_POLYGON_OFFSET_UNITS), 1);
        GLint buffer = 0;
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
        draws.push_back({static_cast<GLuint>(buffer), first, count});
        ++total;
        draw(mode, first, count);
    }
    SheetProbe() {
        total = 0;
        writes.clear();
        draws.clear();
        upload = std::exchange(glBufferSubData, store);
        draw = std::exchange(glDrawArrays, submit);
    }
    ~SheetProbe() {
        glBufferSubData = upload;
        glDrawArrays = draw;
    }
};

struct SheetScene {
    MigrationCapture& capture;
    Systems::SHIELD_WorldSystem world;
    Systems::WaterSystem water;
    std::shared_ptr<Chunk> chunk;
    Camera camera;
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ParticlePass particles;
    WaterfallPass pass;
    GLuint fbo = 0, lit = 0, depth = 0;
    GLuint first = 0, second = 0;
    float landing = 0;
    std::vector<Pixel> pixels;
    using Range = SheetProbe::Range;

    static Systems::TerrainGenParams params() {
        auto p = Test::SyntheticTerrainParams();
        p.height_offset = 200;
        p.base_amplitude = p.peaks_amplitude = 0;
        p.continental_spline = {{-1, 0}, {1, 0}};
        p.rivers_enabled = true;
        p.river_pv_min = -2;
        p.river_pv_max = 2;
        return p;
    }
    explicit SheetScene(MigrationCapture& recorder)
        : capture(recorder)
        , world(nullptr, nullptr, params(), 777)
        , water(nullptr, &world)
        , chunk(std::make_shared<Chunk>(IVec3(0))) {
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glCreateFramebuffers(1, &fbo);
        glCreateTextures(GL_TEXTURE_2D, 1, &lit);
        glCreateTextures(GL_TEXTURE_2D, 1, &depth);
        glTextureStorage2D(lit, 1, GL_RGBA16F, kSide, kSide);
        glTextureStorage2D(depth, 1, GL_DEPTH_COMPONENT32F, kSide, kSide);
        glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, lit, 0);
        glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
        SheetProbe::target = fbo;
        ctx.registry = &fixture_resources;
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, fbo);
        ctx.screen_width = ctx.screen_height = 2 * kSide;
        ctx.internal_width = ctx.internal_height = kSide;
        ctx.time_seconds = 2.25f;
        ctx.sun.color = {.8f, .9f, 1.f};
        ctx.sun.intensity = .75f;
        ctx.camera = &camera;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        particles.init_buffers();
        water.InitializeGeneratedWater(*chunk);
    }
    ~SheetScene() {
        pass.destroy_geometry();
        particles.destroy_buffers();
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &lit);
        glDeleteTextures(1, &depth);
    }

    // Only sites 1 and 227 are wet. They use distinct offsets and buffers.
    WaterfallPass::PreparedGeometry bake() const {
        WaterfallPass::PreparedGeometry geometry;
        for (unsigned i = 0; i < kSites; ++i) {
            const float x = i == 1 ? 3.f : i == kPage ? 13.f : 8.f;
            const bool dry = x == 8;
            const float top = dry ? world.GetTerrainHeightAt(x, 3) : landing + 8;
            const float bottom = dry ? world.GetTerrainHeightAt(x, 9) : landing;
            geometry.sites.push_back({.crest = {x, top, 3},
                                      .foot = {x, bottom, 9},
                                      .drop_height = 8,
                                      .run_length = 6,
                                      .width = 3,
                                      .flow_dir = {0, 1}});
            const auto quad =
                [&](float width, float y0, float y1, float z0, float z1, glm::vec3 normal) {
                    for (int corner : {0, 1, 2, 0, 2, 3}) {
                        const bool foot = corner == 1 || corner == 2;
                        geometry.vertices.insert(geometry.vertices.end(),
                                                 {x + (corner < 2 ? -width : width),
                                                  foot ? y1 : y0,
                                                  foot ? z1 : z0,
                                                  normal.x,
                                                  normal.y,
                                                  normal.z});
                    }
                };
            quad(1.5f, top, bottom, 3, 9, {0, 0, 1});
            quad(2.4f, bottom + .1f, bottom + .1f, 6.6f, 11.4f, {0, 1, 0});
        }
        return geometry;
    }

    void adopt() {
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        for (const float x : {3.f, 13.f})
            for (const float z : {3.f, 9.f})
                landing = std::max(landing, world.GetTerrainHeightAt(x, z) + 2);
        camera.Position = {8, landing + 10, 20};
        ctx.view = glm::mat4(1);
        // Shear Z into Y so the two horizontal pools have measurable area.
        ctx.projection = glm::mat4(0);
        ctx.projection[0].x = 1.f / 8;
        ctx.projection[1].y = 1.f / 10;
        ctx.projection[2].y = -.05f;
        ctx.projection[3] = {-1, -landing / 10, .5f, 1};
        pass.begin_adoption(bake());
        ASSERT_FALSE(pass.adopt_next(&particles, LUMINUMBRA_SOURCE_ROOT));
        ASSERT_EQ(SheetProbe::writes.size(), 1u);
        const auto abandoned = SheetProbe::writes.front().buffer;
        EXPECT_TRUE(glIsBuffer(abandoned));
        particles.rebuild_emitter_descriptors(777, 0);
        EXPECT_EQ(particles.emitter_descriptors().size(), 1u);
        pass.update_liveness(world, &particles);
        particles.update(.25f);
        EXPECT_EQ(particles.frame_instance_count(), 0u);
        pass.execute(ctx);
        EXPECT_TRUE(SheetProbe::draws.empty());
        pass.begin_adoption(bake());
        EXPECT_FALSE(glIsBuffer(abandoned));
        SheetProbe::writes.clear();
        for (unsigned i = 0; i < 32; ++i) {
            ASSERT_EQ(pass.adopt_next(&particles, LUMINUMBRA_SOURCE_ROOT), i == 31);
            particles.rebuild_emitter_descriptors(777, 1);
            EXPECT_EQ(particles.emitter_descriptors().size(), i + 1);
            ASSERT_EQ(SheetProbe::writes.size(), std::min(i + 1, 2u));
        }
        first = SheetProbe::writes[0].buffer;
        second = SheetProbe::writes[1].buffer;
        ASSERT_NE(first, second);
        EXPECT_EQ(SheetProbe::writes,
                  (std::vector<Range>{{first, 0, kPage * 288}, {second, 0, 288}}));
    }

    void heights(float rise, bool dry = false) {
        const int res = chunk->current_water_resolution.load();
        ASSERT_GE(res, 4);
        for (int z = 0; z < res; ++z)
            for (int x = 0; x < res; ++x) {
                const auto cell = static_cast<std::size_t>(z * res + x);
                const bool wet = !dry && (x < res / 3 || x >= res - res / 3);
                chunk->water_depth_mm[cell] = wet ? 1000 : 0;
                const float shift = x < res / 3 ? rise : -rise;
                chunk->water_level_data[cell] = landing + (z < res / 2 ? 8 + shift : shift * .5f);
            }
        SheetProbe::writes.clear();
        for (unsigned i = 0; i < kSites; i += 16)
            pass.update_liveness(world, &particles, {8, landing + 4, 8});
        for (unsigned i = 0; i < kSites; ++i)
            EXPECT_EQ(pass.sheet_diagnostic(i).live_factor,
                      !dry && (i == 1 || i == kPage) ? 1.f : 0.f);
    }

    void pages(const std::string& label, float rise) {
        for (const bool last : {false, true}) {
            const auto buffer = last ? second : first;
            const unsigned count = last ? 1 : kPage;
            std::vector<float> page(count * 72);
            auto bytes = std::as_writable_bytes(std::span(page));
            glGetNamedBufferSubData(buffer, 0, static_cast<GLsizeiptr>(bytes.size()), bytes.data());
            const auto base = last ? 0u : 72u;
            const float shift = last ? -rise : rise;
            for (unsigned vertex = 0; vertex < 12; ++vertex) {
                const float top = landing + 8 + shift;
                const float foot = landing + shift * .5f;
                const float y = vertex >= 6                                 ? foot + .1f
                                : vertex == 0 || vertex == 3 || vertex == 5 ? top
                                                                            : foot;
                EXPECT_EQ(page[base + vertex * 6 + 1], y);
            }
            capture.plane(
                label + (last ? "_tail" : "_page"), count, 1, "Site288", bytes.size(), bytes);
        }
    }

    void frame(const std::string& name,
               bool enabled,
               bool diagnostic = false,
               bool hidden = false,
               bool dry = false) {
        SCOPED_TRACE(name);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(1, 2, 3, 4);
        constexpr std::array<GLenum, 4> enables{
            GL_DEPTH_TEST, GL_POLYGON_OFFSET_FILL, GL_BLEND, GL_CULL_FACE};
        for (const auto cap : enables) {
            if (enabled)
                glEnable(cap);
            else
                glDisable(cap);
        }
        glPolygonOffset(-3, -4);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_FALSE);
        glClearTexImage(lit, 0, GL_RGBA, GL_FLOAT, nullptr);
        const float initial = hidden ? .75f : .25f;
        glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &initial);
        SheetProbe::draws.clear();
        pass.execute(ctx);
        std::vector<Range> expected;
        if (!dry) {
            if (diagnostic)
                expected = {{first, 12, 6}, {first, 18, 6}, {second, 0, 6}, {second, 6, 6}};
            else
                expected = {{first, 12, 12}, {second, 0, 12}};
        }
        EXPECT_EQ(SheetProbe::draws, expected);
        EXPECT_EQ(pass.sheet_diagnostic(1).frame_sheet_draws, dry ? 0u : 2u);
        EXPECT_EQ(pass.sheet_diagnostic(0).sheet_draws, 0u);
        EXPECT_EQ(pass.sheet_diagnostic(1).sheet_draws, dry ? 0u : 1u);
        EXPECT_EQ(pass.sheet_diagnostic(kPage).sheet_draws, dry ? 0u : 1u);
        for (const auto cap : enables)
            EXPECT_EQ(glIsEnabled(cap), enabled);
        EXPECT_EQ(sheet_state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_TRUE(sheet_state(GL_DEPTH_WRITEMASK));
        EXPECT_EQ(sheet_state(GL_POLYGON_OFFSET_FACTOR), 0);
        EXPECT_EQ(sheet_state(GL_POLYGON_OFFSET_UNITS), 0);
        EXPECT_EQ(sheet_state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(sheet_state(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(fbo));
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{0, 0, kSide, kSide}));
        pixels.resize(kArea);
        std::vector<float> after(kArea);
        glReadPixels(0, 0, kSide, kSide, GL_RGBA, GL_HALF_FLOAT, pixels.data());
        glReadPixels(0, 0, kSide, kSide, GL_DEPTH_COMPONENT, GL_FLOAT, after.data());
        EXPECT_EQ(after, std::vector<float>(kArea, initial));
        EXPECT_EQ(std::any_of(pixels.begin(), pixels.end(), [](auto p) { return p != Pixel{}; }),
                  !hidden && !dry);
        capture.plane(name + "_lit",
                      kSide,
                      kSide,
                      "RGBA16F",
                      kSide * sizeof(Pixel),
                      std::as_bytes(std::span(pixels)));
        capture.plane(name + "_depth",
                      kSide,
                      kSide,
                      "D32F",
                      kSide * sizeof(float),
                      std::as_bytes(std::span(after)));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    void diagnostics(bool hidden) {
        DiagnosticTargets deferred, forward;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostic(deferred, table, &forward);
        GBuffer base{};
        base.owner = ctx.registry;
        base.target = ctx.fullscreen.scene.target;
        base.images[0] = RenderProbe::Texture(ctx, "base", lit);
        ASSERT_TRUE(diagnostic.attach(base, {kSide, kSide}));
        diagnostic.detach();
        const std::string name = hidden ? "blocked" : "diagnostic";
        frame(name, true, true, hidden);
        ASSERT_TRUE(diagnostic.complete());
        ASSERT_NE(forward.texture(), 0u);
        const auto json = table.json();
        EXPECT_EQ(json.find("waterfall/sheet-pool/0"), std::string::npos);
        EXPECT_NE(json.find("waterfall/sheet-pool/1/pool"), std::string::npos);
        EXPECT_NE(json.find("waterfall/sheet-pool/227/pool"), std::string::npos);
        std::vector<DiagnosticId> ids(kArea);
        glGetTextureImage(forward.texture(),
                          0,
                          GL_RGBA_INTEGER,
                          GL_UNSIGNED_INT,
                          static_cast<GLsizei>(ids.size() * sizeof(DiagnosticId)),
                          ids.data());
        for (unsigned id = 1; id <= 4; ++id)
            EXPECT_EQ(std::count(ids.begin(), ids.end(), DiagnosticId{id, id, 0, 513}) > 0,
                      !hidden);
        if (hidden) {
            EXPECT_EQ(ids, std::vector<DiagnosticId>(kArea));
        }
        capture.plane(name + "_ids",
                      kSide,
                      kSide,
                      "RGBA32UI",
                      kSide * sizeof(DiagnosticId),
                      std::as_bytes(std::span(ids)));
    }
};

TEST(RhiMigration, SheetRangesAndSpray) {
    luminumbra_shieldrt::HiddenGlContext context("waterfall-sheets");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    SheetProbe probe;
    SheetScene scene(capture);
    ASSERT_TRUE(scene.pass.shader() && scene.pass.shader()->IsValid());
    ASSERT_NO_FATAL_FAILURE(scene.adopt());
    scene.heights(0);
    EXPECT_TRUE(SheetProbe::writes.empty());
    scene.pages("initial", 0);
    scene.frame("initial", false);
    const auto before = scene.pixels;
    scene.heights(1);
    // Fifteen 16-site visits left the cursor at 12. The tail updates before site 1.
    EXPECT_EQ(SheetProbe::writes,
              (std::vector<SheetProbe::Range>{{scene.second, 0, 288}, {scene.first, 288, 288}}));
    scene.pages("moved", 1);
    scene.particles.update(.25f);
    // Unified waterfall selection drives spray for both live sites (1 and kPage).
    ASSERT_EQ(scene.particles.frame_instance_count(), 40u);
    std::vector<ParticlePass::InstanceRecord> spray(40);
    auto bytes = std::as_writable_bytes(std::span(spray));
    glGetNamedBufferSubData(
        scene.particles.instance_buffer(0), 0, static_cast<GLsizeiptr>(bytes.size()), bytes.data());
    capture.plane("spray", 40, 1, "Instance24", bytes.size(), bytes);
    scene.frame("moved", true);
    EXPECT_NE(scene.pixels, before);
    const auto moved = scene.pixels;
    scene.ctx.frozen_replay = true;
    scene.frame("replay", false);
    EXPECT_EQ(scene.pixels, moved);
    scene.ctx.frozen_replay = false;
    scene.diagnostics(false);
    EXPECT_EQ(scene.pixels, moved);
    scene.diagnostics(true);
    scene.heights(0, true);
    scene.particles.update(2);
    EXPECT_EQ(scene.particles.frame_instance_count(), 0u);
    scene.frame("dry", false, false, false, true);
    scene.pass.destroy_geometry();
    EXPECT_FALSE(glIsBuffer(scene.first));
    EXPECT_FALSE(glIsBuffer(scene.second));
    EXPECT_EQ(SheetProbe::total, 14u);
    capture.finish(
        SheetProbe::total, 0, "sheets-pools/lit/greater/write/offset0/vao0/restored", glGetError());
}

TEST(WaterfallDraw, RefusesPartialPagesStaleGenerationsAndInvalidRangesBeforeBinding) {
    luminumbra_shieldrt::HiddenGlContext context("waterfall-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    Rhi::WaterfallGeometry geometry;
    std::vector<float> page(kPage * 72);
    std::array<float, 72> tail{};
    geometry.begin(kSites);
    EXPECT_THROW(geometry.append(tail), std::length_error);
    geometry.append(page);
    EXPECT_FALSE(geometry.handle());
    EXPECT_THROW(geometry.update(0, tail), std::out_of_range);
    geometry.append(tail);
    ASSERT_TRUE(geometry.handle());
    EXPECT_THROW(geometry.update(kSites, tail), std::out_of_range);
    WaterfallPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.shader() && pass.shader()->IsValid());
    RenderResourceRegistry registry;
    Rhi::WaterfallBindings bindings;
    std::array<Rhi::WaterfallSheet, 2> sheets{{{0, {}}, {1, {}}}};
    std::array<unsigned char, kSites> submitted{};
    Rhi::WaterfallDraw command{.resources = registry,
                               .target = {},
                               .window = true,
                               .extent = {32, 32},
                               .program = pass.shader()->handle(),
                               .bindings = bindings,
                               .geometry = geometry.handle(),
                               .sheets = sheets,
                               .submitted = submitted,
                               .write = {},
                               .diagnostic_source = pass.shader().get()};
    glUseProgram(0);
    glDisable(GL_BLEND);
    glViewport(1, 2, 3, 4);
    const auto reject = [&] {
        EXPECT_FALSE(Rhi::current_device().graphics().draw_waterfalls(command));
        EXPECT_EQ(sheet_state(GL_CURRENT_PROGRAM), 0);
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 3, 4}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    sheets[1].index = kSites;
    reject();
    sheets[1].index = 0;
    reject();
    sheets[1].index = 1;
    command.window = false;
    reject();
    command.window = true;
    geometry.reset();
    geometry.begin(kSites);
    geometry.append(page);
    geometry.append(tail);
    EXPECT_NE(geometry.handle(), command.geometry);
    reject();
}
} // namespace
