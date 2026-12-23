#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "rendering/FarLodSystem.h"
#include "rendering/rhi/gl/FarVolumeGlBackend.h"
#include "rhi_far_fixture.h"

namespace Luminumbra::TestSupport::Far {
using namespace Rendering;
namespace {
// Observe the stores actually consumed by the public legacy host, in draw order.
struct LegacyDraws {
    static inline PFNGLDRAWELEMENTSPROC submit;
    static inline MigrationCapture* output;
    static inline unsigned count;
    static inline std::array<GLuint, 2> arrays, vertices, indices;
    static void APIENTRY draw(GLenum mode, GLsizei n, GLenum type, const void* offset) {
        ASSERT_LT(count, 2u);
        const auto label = count == 0 ? "legacy_terrain" : "legacy_water";
        arrays[count] = binding(GL_VERTEX_ARRAY_BINDING);
        GLint vertex = 0;
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &vertex);
        vertices[count] = static_cast<GLuint>(vertex);
        indices[count] = binding(GL_ELEMENT_ARRAY_BUFFER_BINDING);
        GLint bytes = 0;
        glGetNamedBufferParameteriv(vertices[count], GL_BUFFER_SIZE, &bytes);
        ASSERT_GT(bytes, 0);
        store(*output,
              std::string(label) + "_vertices",
              vertices[count],
              0,
              static_cast<unsigned>(bytes),
              sizeof(VoxelVertex));
        store(*output,
              std::string(label) + "_indices",
              indices[count],
              0,
              static_cast<unsigned>(n) * 4,
              4);
        submit(mode, n, type, offset);
        Pixels pixels;
        pixels.read(*output, label);
        EXPECT_GT(pixels.depth[width / 2], 0);
        EXPECT_EQ(pixels.material[width / 2] == FarLodSystem::kFarWaterMaterialId, count == 1);
        ++count;
    }
    explicit LegacyDraws(MigrationCapture& capture) {
        output = &capture;
        count = 0;
        submit = std::exchange(glDrawElements, draw);
    }
    ~LegacyDraws() {
        glDrawElements = submit;
        output = nullptr;
    }
};
} // namespace

void legacy(MigrationCapture& capture, unsigned& draws) {
    Sources files;
    auto shader = files.compile(R"(#version 450 core
layout(location=0) in vec3 position;
layout(location=2) in uint material;
uniform mat4 model;
flat out uint id;
out gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[1]; };
void main(){
    vec3 p = (model * vec4(position,1)).xyz;
    gl_Position = vec4(p.xz/256+1, 0.75+p.y/128, 1);
    gl_ClipDistance[0]=1;
    id=material;
})",
                                R"(#version 450 core
flat in uint id;
layout(location=0) out vec4 color;
layout(location=1) out uint material;
void main(){material=id; color=vec4(float(id&255u)/255,0.5,1,1);}
)");
    ASSERT_TRUE(shader.IsValid());
    shader.use();
    JobSystem jobs;
    jobs.startup(1);
    auto params = Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.height_offset = -12;
    params.caves_enabled = params.island_mask_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    FarLodSystem far;
    far.attach_job_system(&jobs);
    far.set_horizon(FarLodSystem::kF1OuterRangeMeters, FarLodSystem::kF1OuterRangeMeters + 50);
    for (int i = 0; i < 4; ++i) {
        far.update(world, {-256, 200, -256});
        far.wait_for_world_readers();
    }
    // Only the negative camera region intersects all four planes.
    const glm::vec4 planes[6]{{1, 0, 0, 511}, {-1, 0, 0, -1}, {0, 0, 1, 511}, {0, 0, -1, -1}};
    std::size_t submitted = 0, indices = 0;
    {
        LegacyDraws trace(capture);
        far.draw_gbuffer(shader, glm::mat4(1), planes, submitted, indices);
    }
    EXPECT_EQ(submitted, 2u);
    EXPECT_EQ(LegacyDraws::count, 2u);
    EXPECT_GT(indices, 0u);
    EXPECT_EQ(far.stats().water_sheet_draws, 1u);
    draws += LegacyDraws::count;
    EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), 0u);
    EXPECT_FALSE(glIsEnabled(GL_CLIP_DISTANCE0));
    EXPECT_FALSE(glIsEnabled(GL_POLYGON_OFFSET_FILL));
    far.shutdown();
    jobs.shutdown();
    for (unsigned i = 0; i < LegacyDraws::count; ++i) {
        EXPECT_FALSE(glIsVertexArray(LegacyDraws::arrays[i]));
        EXPECT_FALSE(glIsBuffer(LegacyDraws::vertices[i]));
        EXPECT_FALSE(glIsBuffer(LegacyDraws::indices[i]));
    }
}
namespace {
struct ShortIndex {
    static inline PFNGLBUFFERDATAPROC allocate;
    static inline unsigned attempts;
    static void APIENTRY upload(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
        if (target == GL_ELEMENT_ARRAY_BUFFER) {
            ++attempts;
            size -= 4;
        }
        allocate(target, size, data, usage);
    }
    ShortIndex() {
        attempts = 0;
        allocate = std::exchange(glBufferData, upload);
    }
    ~ShortIndex() {
        glBufferData = allocate;
    }
};

TEST(RhiMigration, FarUploadOwnership) {
    luminumbra_shieldrt::HiddenGlContext context("Far upload");
    if (!context.ready())
        GTEST_SKIP() << context.error();
    using luminumbra_shieldrt::GlString;
    MigrationCapture capture(GlString(GL_RENDERER), GlString(GL_VERSION));
    Target target;
    unsigned draws = 0;
    legacy(capture, draws);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    Sources files;
    auto shader = files.compile(R"(#version 450 core
layout(location=0) in vec3 position;
layout(location=1) in vec2 normal;
layout(location=2) in uint material;
flat out uint id;
out vec2 n;
void main(){ gl_Position=vec4(position.xz/16-1,0.5,1); n=normal; id=material; }
)",
                                R"(#version 450 core
flat in uint id;
in vec2 n;
layout(location=0) out vec4 color;
layout(location=1) out uint material;
void main(){color=vec4(n*0.5+0.5,0.25,1);material=id;}
)");
    ASSERT_TRUE(shader.IsValid());
    shader.use();
    FarVolumeRenderMesh mesh;
    mesh.content = World::FarVolumeContent::Mixed;
    mesh.vertices = {{{0, 0, 0}, {-127, 63}, 7},
                     {{32, 0, 0}, {127, -63}, 8},
                     {{32, 0, 32}, {0, 0}, 9},
                     {{0, 0, 32}, {70, 35}, 11}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    GLuint vao = 0, vbo = 0;
    glCreateVertexArrays(1, &vao);
    glCreateBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    FarVolumeGlDriver driver({4096, 4096, 1});
    auto pooled = UploadFarVolumeGpu(mesh, driver);
    ASSERT_NE(pooled, nullptr);
    {
        ShortIndex fault;
        EXPECT_EQ(UploadFarVolumeGpu(mesh, driver), nullptr);
        EXPECT_EQ(fault.attempts, 1u);
    }
    EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), vao);
    EXPECT_EQ(binding(GL_ARRAY_BUFFER_BINDING), vbo);
    auto fallback = UploadFarVolumeGpu(mesh, driver);
    ASSERT_NE(fallback, nullptr);
    Pixels previous;
    for (bool pool : {true, false}) {
        const auto& allocation =
            dynamic_cast<const FarVolumeGlAllocation&>(*(pool ? pooled : fallback));
        const std::string label = pool ? "pooled" : "fallback";
        ASSERT_EQ(allocation.pooled(), pool);
        target.clear();
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        const bool drawn = DrawFarVolumeGpu(allocation, driver);
        GLint vertices = 0, indices = 0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5, &vertices);
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 6, &indices);
        driver.UnbindLiveOwnership();
        ASSERT_TRUE(drawn);
        EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
        ++draws;
        store(capture,
              label + "_vertices",
              static_cast<GLuint>(vertices),
              0,
              mesh.vertices.size() * 12,
              12);
        store(capture,
              label + "_indices",
              static_cast<GLuint>(indices),
              0,
              mesh.indices.size() * 4,
              4);
        Pixels pixels;
        pixels.read(capture, label);
        EXPECT_EQ(pixels.depth[0], 0.5f);
        if (pool)
            previous = pixels;
        else
            EXPECT_EQ(previous, pixels);
        EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), vao);
        EXPECT_EQ(binding(GL_ARRAY_BUFFER_BINDING), vbo);
    }
    fallback.reset();
    pooled.reset();
    auto reused = UploadFarVolumeGpu(mesh, driver);
    ASSERT_NE(reused, nullptr);
    EXPECT_TRUE(dynamic_cast<const FarVolumeGlAllocation&>(*reused).pooled());
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    capture.finish(draws, 0, "terrain-water-pooled-fallback-restored", glGetError());
}
} // namespace
} // namespace Luminumbra::TestSupport::Far
