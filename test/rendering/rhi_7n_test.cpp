#include "pass_resource_probe.h"
#include "rendering/passes/PlantProcgenPass.h"
#include "rhi_7nl_gbuffer.h"

#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
using TestSupport::MigrationGBuffer;

// Observe real allocations independently of the active element range.
struct PlantUploads {
    static inline PFNGLBUFFERDATAPROC allocate;
    static inline PFNGLBUFFERSUBDATAPROC replace;
    static inline unsigned allocations, replacements;
    static void APIENTRY data(GLenum target, GLsizeiptr size, const void* bytes, GLenum usage) {
        ++allocations;
        allocate(target, size, bytes, usage);
    }
    static void APIENTRY sub(GLenum target, GLintptr offset, GLsizeiptr size, const void* bytes) {
        ++replacements;
        replace(target, offset, size, bytes);
    }
    PlantUploads() {
        allocations = replacements = 0;
        allocate = std::exchange(glBufferData, data);
        replace = std::exchange(glBufferSubData, sub);
    }
    ~PlantUploads() {
        glBufferData = allocate;
        glBufferSubData = replace;
    }
};

struct Branches {
    std::vector<PlantProcgenPass::Vertex> vertices;
    std::vector<u32> indices;

    void add(float x, float distance, glm::vec3 color, bool reverse) {
        const auto first = static_cast<u32>(vertices.size());
        for (auto corner : {glm::vec2(-.4f, -.75f),
                            glm::vec2(.4f, -.75f),
                            glm::vec2(.4f, .75f),
                            glm::vec2(-.4f, .75f)})
            vertices.push_back({{(x + corner.x) * distance, corner.y * distance, -distance},
                                {0, 0, 1},
                                {0, 0},
                                color});
        constexpr std::array<u32, 6> quad{0, 1, 2, 0, 2, 3};
        for (unsigned i = 0; i < quad.size(); ++i)
            indices.push_back(first + quad[reverse ? quad.size() - 1 - i : i]);
    }
};

void check_branches(const MigrationGBuffer& scene,
                    const MigrationGBuffer::Pixels& off,
                    const MigrationGBuffer::Pixels& p,
                    unsigned count) {
    const auto centre = scene.h / 2 * scene.w;
    const auto lhs = centre + scene.w / 6;
    const auto rhs = centre + scene.w * 5 / 6;
    const auto middle = centre + scene.w / 2;
    EXPECT_GT(p.depth[lhs], off.depth[lhs]);
    EXPECT_EQ(p.albedo[lhs][0], 255);
    EXPECT_EQ(p.normal[lhs][3], 3);
    EXPECT_NE(p.position[lhs], off.position[lhs]);
    EXPECT_NE(p.material[lhs], off.material[lhs]);
    EXPECT_EQ(p.depth[middle], off.depth[middle]);
    EXPECT_EQ(p.albedo[middle], off.albedo[middle]);
    if (count > 6) {
        EXPECT_EQ(p.albedo[rhs][1], 255);
        EXPECT_GT(p.depth[rhs], off.depth[rhs]);
    } else {
        EXPECT_EQ(p.albedo[rhs], off.albedo[rhs]);
        EXPECT_EQ(p.depth[rhs], off.depth[rhs]);
    }
}

void replacements(MigrationCapture& output, bool ladder, unsigned& draws) {
    MigrationGBuffer scene(output, ladder);
    ASSERT_NE(RenderProbe::Framebuffer(scene.target), 0u);
    PlantProcgenPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    Branches left;
    left.add(-1, 2, {1, .25f, 0}, false);
    Branches all = left;
    all.add(0, 8, {0, 0, 1}, false); // Behind the terrain
    all.add(1, 3, {0, 1, .25f}, true);
    const auto upload = [&](const Branches& mesh, u64 key, unsigned growth, unsigned reuse) {
        GLuint vao = 0, element = 0;
        glCreateVertexArrays(1, &vao);
        glCreateBuffers(1, &element);
        glBindVertexArray(vao);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, element);
        PlantUploads trace;
        pass.set_plants(mesh.vertices, mesh.indices, key);
        EXPECT_EQ(trace.allocations, growth);
        EXPECT_EQ(trace.replacements, reuse);
        EXPECT_EQ(scene.state(GL_VERTEX_ARRAY_BINDING), static_cast<GLint>(vao));
        EXPECT_EQ(scene.state(GL_ELEMENT_ARRAY_BUFFER_BINDING), static_cast<GLint>(element));
        EXPECT_EQ(scene.state(GL_ARRAY_BUFFER_BINDING), 0);
        glBindVertexArray(0);
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(1, &element);
        EXPECT_EQ(pass.signature(), key);
    };
    const auto render = [&](const std::string& label, unsigned count, bool diagnostics = true) {
        SCOPED_TRACE(scene.prefix + label);
        scene.reset(false, diagnostics);
        const auto off = scene.read_pixels();
        scene.submit(false, count / 3, draws, [&] { pass.execute(scene.ctx, scene.camera); });
        const auto p = scene.read_pixels();
        scene.record(label, p);
        EXPECT_EQ(p.motion, off.motion);
        EXPECT_EQ(scene.table.resolve(3), nullptr);
        if (!count) {
            EXPECT_EQ(scene.table.resolve(2), nullptr);
            EXPECT_EQ(p, off);
        } else {
            check_branches(scene, off, p, count);
            if (diagnostics) {
                const auto* batch = scene.table.resolve(2);
                EXPECT_NE(batch, nullptr);
                EXPECT_NE(scene.table.json().find("plants/batch/" +
                                                  std::to_string(pass.signature()) + "/indices/" +
                                                  std::to_string(count)),
                          std::string::npos);
                if (batch) {
                    for (std::size_t i = 0; i < p.depth.size(); ++i)
                        EXPECT_EQ(p.surface[i],
                                  p.depth[i] > off.depth[i] ? *batch : off.surface[i]);
                }
            }
        }
        return p;
    };
    upload(left, 1, 2, 0);
    render("disabled", 0);
    pass.set_enabled(true);
    const auto first = render("initial", 6);
    upload(all, 1, 0, 0);
    EXPECT_EQ(pass.index_count(), 6u);
    EXPECT_EQ(render("unchanged", 6), first);
    upload(all, 2, 2, 0);
    const auto grown = render("grown", 18);
    upload(left, 3, 0, 2);
    EXPECT_EQ(pass.index_count(), 6u);
    EXPECT_EQ(render("shrunk", 6), first);
    upload({}, 4, 0, 0);
    EXPECT_EQ(pass.index_count(), 0u);
    render("empty", 0);
    upload(all, 4, 0, 2);
    EXPECT_EQ(render("repopulated", 18), grown);
    scene.ctx.frozen_replay = true;
    scene.ctx.registry = nullptr;
    scene.ctx.gbuffer_fbo = {};
    auto shipping = render("replay", 18, false);
    shipping.surface = grown.surface;
    EXPECT_EQ(shipping, grown);
    pass.destroy_buffers();
    EXPECT_EQ(pass.index_count(), 0u);
    EXPECT_EQ(pass.signature(), 0u);
    pass.reset_shader();
}

TEST(RhiMigration, PlantReplaceAndOcclude) {
    luminumbra_shieldrt::HiddenGlContext context("plant-replacement");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    unsigned draws = 0;
    for (bool ladder : {false, true})
        replacements(capture, ladder, draws);
    EXPECT_EQ(draws, 12u);
    capture.finish(draws, 0, "plants/mrt4/greater/write/no-cull/no-blend/unit4/vao0", glGetError());
}
} // namespace
