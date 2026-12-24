#include "rendering/passes/FarWorldPassUniforms.h"
#include "rendering/rhi/gl/FarVolumeGlBackend.h"
#include "rhi_far_fixture.h"
#include <glm/gtc/matrix_transform.hpp>

namespace Luminumbra::TestSupport::Far {
namespace {
using namespace Rendering;

// The two half-open cells meet at x=0. Use a top-down projection to put
// exactly one pixel centre inside each square metre on both sides.
FarVolumeRenderMesh sheet(bool water) {
    FarVolumeRenderMesh mesh;
    mesh.content = World::FarVolumeContent::Mixed;
    for (double z : {768., 784.}) {
        for (double x : {0., 16.}) {
            FarTileVertex vertex;
            EXPECT_TRUE(EncodeFarTileVertex(
                {x + (water ? 0 : 1008), 0, z}, {0, 1, 0}, water ? 200u : 1u, 1024, vertex));
            mesh.vertices.push_back(vertex);
        }
    }
    mesh.indices = {0, 2, 1, 1, 2, 3};
    return mesh;
}

struct Ladder {
    GLuint fbo = 0, sentinel = 0, vao = 0, lut = 0;
    std::array<GLuint, 6> images{};
    FarWorldPassUniforms uniforms;
    GLint alignment = 0;
    unsigned draws = 0;
    void init(Shader& shader) {
        glCreateFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glCreateTextures(GL_TEXTURE_2D, 6, images.data());
        constexpr GLenum formats[]{
            GL_RGB16F, GL_RGBA8, GL_RGBA8, GL_RG16F, GL_RG16F, GL_DEPTH_COMPONENT32F};
        GLenum outputs[5]{};
        for (unsigned i = 0; i < images.size(); ++i) {
            glTextureStorage2D(images[i], 1, formats[i], width, height);
            if (i < 5)
                outputs[i] = GL_COLOR_ATTACHMENT0 + i;
            glNamedFramebufferTexture(fbo, i < 5 ? outputs[i] : GL_DEPTH_ATTACHMENT, images[i], 0);
        }
        glDrawBuffers(5, outputs);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glViewport(0, 0, width, height);
        glClearDepth(0);
        shader.use();
        uniforms.Cache(shader);
        ASSERT_TRUE(uniforms.SupportsRecords());
        const auto view =
            glm::lookAt(glm::vec3(0, 256, -248), glm::vec3(0, 0, -248), glm::vec3(0, 0, -1));
        shader.setMat4("view", view);
        glm::mat4 projection(1);
        projection[0][0] = 1.f / 16;
        projection[1][1] = 1.f / 8;
        projection[2][2] = 1.f / 512;
        projection[3][2] = 1;
        shader.setMat4("projection", projection);
        shader.setMat3("u_normalViewMatrix", glm::mat3(view));
        shader.setInt("u_forceFlat", 1);
        glCreateTextures(GL_TEXTURE_2D, 1, &lut);
        glTextureStorage2D(lut, 1, GL_RGBA32F, 256, 4);
        constexpr float texel[]{0, 1, 1, 0};
        glClearTexImage(lut, 0, GL_RGBA, GL_FLOAT, texel);
        glBindTextureUnit(0, lut);
        for (const auto& sampler : shader.Reflected().samplers)
            shader.setInt(sampler.name, sampler.type == SamplerType::Sampler2D ? 0 : 1);
        glCreateVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
        glCreateBuffers(1, &sentinel);
        glNamedBufferStorage(sentinel, 8 * alignment + 256, nullptr, 0);
        for (GLuint i = 4; i <= 7; ++i)
            glBindBufferRange(
                GL_SHADER_STORAGE_BUFFER, i, sentinel, alignment * static_cast<GLintptr>(i), 128);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, sentinel);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glEnable(GL_POLYGON_OFFSET_POINT);
        glEnable(GL_POLYGON_OFFSET_LINE);
        glPolygonOffset(3, 5);
        glDisable(GL_DEPTH_TEST);
        glClipControl(GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    }
    ~Ladder() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(6, images.data());
        glDeleteTextures(1, &lut);
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(1, &sentinel);
    }
    static GLuint storage(unsigned slot) {
        GLint name = 0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, slot, &name);
        return static_cast<GLuint>(name);
    }
    void restored() const {
        for (GLuint i = 4; i <= 7; ++i) {
            EXPECT_EQ(storage(i), sentinel) << i;
            GLint64 start = 0, size = 0;
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, i, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, i, &size);
            EXPECT_EQ(start, static_cast<GLint64>(i) * alignment);
            EXPECT_EQ(size, 128);
        }
        EXPECT_EQ(binding(GL_SHADER_STORAGE_BUFFER_BINDING), 0u);
        EXPECT_EQ(binding(GL_DRAW_INDIRECT_BUFFER_BINDING), sentinel);
        EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), vao);
        EXPECT_EQ(binding(GL_CLIP_ORIGIN), GL_UPPER_LEFT);
        EXPECT_EQ(binding(GL_CLIP_DEPTH_MODE), GL_NEGATIVE_ONE_TO_ONE);
        EXPECT_FALSE(glIsEnabled(GL_CLIP_DISTANCE0));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        GLfloat factor = 0, units = 0;
        glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &factor);
        glGetFloatv(GL_POLYGON_OFFSET_UNITS, &units);
        EXPECT_EQ(factor, 3);
        EXPECT_EQ(units, 5);
        for (auto cap : {GL_POLYGON_OFFSET_FILL, GL_POLYGON_OFFSET_LINE, GL_POLYGON_OFFSET_POINT})
            EXPECT_TRUE(glIsEnabled(static_cast<GLenum>(cap)));
    }
    // Record mode binds the complete stores. The fallback rebases both ranges
    // for each tile. Read only the initialized portion in either case.
    static void geometry(MigrationCapture& capture,
                         const std::string& label,
                         const FarVolumePoolSlot& slot,
                         bool ranged) {
        const auto range = [&](GLuint index, std::uint64_t offset, std::uint64_t bytes) {
            GLint64 start = 0, size = 0;
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, index, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, index, &size);
            EXPECT_EQ(start, ranged ? static_cast<GLint64>(offset) : 0);
            if (ranged) {
                EXPECT_EQ(size, static_cast<GLint64>(bytes));
            }
        };
        range(5, slot.vertex_offset, slot.vertex_bytes);
        range(6, slot.index_offset, slot.index_bytes);
        store(capture, label + "_vertices", storage(5), slot.vertex_offset, slot.vertex_bytes, 12);
        store(capture, label + "_indices", storage(6), slot.index_offset, slot.index_bytes, 4);
    }
    void read(MigrationCapture& capture, const std::string& label, bool left, bool right) const {
        constexpr GLenum formats[]{GL_RGB, GL_RGBA, GL_RGBA, GL_RG, GL_RG, GL_DEPTH_COMPONENT};
        constexpr GLenum types[]{GL_HALF_FLOAT,
                                 GL_UNSIGNED_BYTE,
                                 GL_UNSIGNED_BYTE,
                                 GL_HALF_FLOAT,
                                 GL_HALF_FLOAT,
                                 GL_FLOAT};
        constexpr const char* names[]{
            "position", "material", "color", "surface", "motion", "depth"};
        constexpr const char* layouts[]{"RGB16F", "RGBA8", "RGBA8", "RG16F", "RG16F", "D32F"};
        for (unsigned i = 0; i < images.size(); ++i) {
            const unsigned stride = width * (i == 0 ? 6u : 4u);
            std::vector<std::uint8_t> bytes(stride * height);
            glGetTextureImage(images[i],
                              0,
                              formats[i],
                              types[i],
                              static_cast<GLsizei>(bytes.size()),
                              bytes.data());
            capture.plane(label + "_" + names[i],
                          width,
                          height,
                          layouts[i],
                          stride,
                          std::as_bytes(std::span(bytes)));
            if (i == 1) {
                for (unsigned p = 0; p < width * height; ++p) {
                    const auto expected =
                        p % width < width / 2 ? (left ? 1 : 0) : (right ? 200 : 0);
                    ASSERT_EQ(bytes[p * 4 + 3], expected) << label << " pixel " << p;
                }
            }
        }
    }
    void records(MigrationCapture& capture, const std::string& label) const {
        for (unsigned i = 4; i <= 7; ++i) {
            ASSERT_NE(storage(i), 0u);
            ASSERT_NE(storage(i), sentinel);
        }
        GLint enabled = 0, integer = 0, divisor = 0, indices = 0;
        glGetVertexAttribiv(8, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
        glGetVertexAttribiv(8, GL_VERTEX_ATTRIB_ARRAY_INTEGER, &integer);
        glGetVertexAttribiv(8, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
        glGetVertexAttribiv(8, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &indices);
        EXPECT_EQ(enabled, 1);
        EXPECT_EQ(integer, 1);
        EXPECT_EQ(divisor, 1);
        store(capture, label + "_attribute8", static_cast<GLuint>(indices), 0, 8, 4);
        store(capture, label + "_records", storage(4), 0, 224, 112);
        const GLuint indirect = binding(GL_DRAW_INDIRECT_BUFFER_BINDING);
        store(capture, label + "_commands", indirect, 0, 40, 20);
        std::array<u32, 10> words{};
        glGetNamedBufferSubData(indirect, 0, sizeof(words), words.data());
        EXPECT_EQ(words[4], 0u);
        EXPECT_EQ(words[9], 1u);
        EXPECT_GT(words[7], 0u);
        EXPECT_GT(words[8], 0u);
    }
    void run(MigrationCapture& capture, bool base_instance) {
        FarVolumeGlDriver driver({65536, 32768, 4, base_instance});
        auto terrain = UploadFarVolumeGpu(sheet(false), driver);
        auto water = UploadFarVolumeGpu(sheet(true), driver);
        ASSERT_TRUE(terrain && water);
        ASSERT_EQ(driver.FarDrawRecordsAvailable(), base_instance);
        const auto& first = dynamic_cast<const FarVolumeGlAllocation&>(*terrain);
        const auto& second = dynamic_cast<const FarVolumeGlAllocation&>(*water);
        ASSERT_TRUE(first.pooled() && second.pooled());
        for (int mode = 0; mode < 4; ++mode) {
            const std::string label =
                (base_instance ? "records" : "fallback") + std::to_string(mode);
            SCOPED_TRACE(label);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            const FarWorldLiveCell cell{0, 0, -16, kFarWorldWaterReady};
            const bool live = mode == 2, arrival = mode == 1, single = mode == 3 && base_instance;
            ASSERT_TRUE(driver.BindLiveOwnership({&cell, live ? 1u : 0u}));
            {
                FarWorldPassUniformScope reset(uniforms);
                FarWorldPrepareDraw prepare = [&](const FarWorldDrawCommand& command) {
                    return uniforms.Prepare(command);
                };
                prepare.allow_records = true;
                FarVolumeDrawBatch batch(driver, prepare);
                for (const auto* tile : {&first, &second}) {
                    const bool left = tile == &first;
                    FarWorldDrawCommand command;
                    command.world_origin = {left ? -1024.f : 0.f, 0, -1024};
                    command.relative_origin = {command.world_origin[0], -256, -776};
                    command.origin_chunk = {left ? -64 : 0, 0, -64};
                    command.index_count = 6;
                    command.live_cell_count = live ? 1 : 0;
                    command.tile_edge_meters = 1024;
                    command.horizontal_outer_clip_meters = 2048;
                    command.view_ray_bias_meters = 0.25;
                    command.arrival_eligible = left && arrival;
                    command.child_local_y_spans[3] = {-2, 4};
                    ASSERT_TRUE(batch.Prepare(*tile, command));
                    ASSERT_EQ(command.use_draw_record, base_instance);
                    if (!command.use_draw_record) {
                        ASSERT_TRUE(DrawFarVolumeGpu(*tile, driver));
                        geometry(capture,
                                 label + (left ? "_terrain" : "_water"),
                                 tile->pool_slot(),
                                 true);
                        ++draws;
                    }
                }
                if (single) {
                    ASSERT_TRUE(driver.UploadFarDrawRecords());
                    ASSERT_TRUE(driver.BindFarDrawRecordPass());
                    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second.pool_slot(), 6, 0));
                    ASSERT_TRUE(driver.DrawOwnedPooledTileRecord(first.pool_slot(), 6, 0));
                    ASSERT_TRUE(driver.DrawOwnedPooledTileRecord(second.pool_slot(), 6, 1));
                    draws += 2;
                } else {
                    ASSERT_TRUE(batch.Finish());
                    if (base_instance)
                        ++draws;
                }
                if (base_instance) {
                    records(capture, label);
                    geometry(capture, label + "_terrain", first.pool_slot(), false);
                    geometry(capture, label + "_water", second.pool_slot(), false);
                }
                if (live)
                    store(capture, label + "_live", storage(7), 0, sizeof(cell), sizeof(cell));
            }
            driver.UnbindLiveOwnership();
            EXPECT_FALSE(driver.SubmissionStateOwned());
            EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
            restored();
            read(capture, label, !arrival, !live);
        }
    }
};

// D3D12 fetches an attribute only from a 32-bit boundary and has no three-component
// 8-bit or 16-bit format. A layered driver converts the whole pool for each draw
// when any enabled attribute breaks either rule (issue 2935).
void expect_direct_fetch(GLuint vao) {
    ASSERT_NE(vao, 0u);
    glBindVertexArray(vao);
    GLint limit = 0, checked = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
    for (GLuint i = 0; i < static_cast<GLuint>(limit); ++i) {
        const auto get = [i](GLenum name) {
            GLint value = 0;
            glGetVertexAttribiv(i, name, &value);
            return value;
        };
        if (!get(GL_VERTEX_ATTRIB_ARRAY_ENABLED))
            continue;
        SCOPED_TRACE(i);
        ++checked;
        const auto slot = static_cast<GLuint>(get(GL_VERTEX_ATTRIB_BINDING));
        GLint64 start = 0;
        GLint stride = 0;
        glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET, slot, &start);
        glGetIntegeri_v(GL_VERTEX_BINDING_STRIDE, slot, &stride);
        EXPECT_EQ((start + get(GL_VERTEX_ATTRIB_RELATIVE_OFFSET)) % 4, 0);
        EXPECT_EQ(stride % 4, 0);
        const auto type = static_cast<GLenum>(get(GL_VERTEX_ATTRIB_ARRAY_TYPE));
        const bool words = type == GL_FLOAT || type == GL_INT || type == GL_UNSIGNED_INT;
        EXPECT_TRUE(words || get(GL_VERTEX_ATTRIB_ARRAY_SIZE) != 3);
    }
    EXPECT_GE(checked, 3);
}

TEST(FarTileLayout, EveryAttributeIsFetchedWithoutDriverConversion) {
    luminumbra_shieldrt::HiddenGlContext context("Far tile layout");
    if (!context.ready())
        GTEST_SKIP() << context.error();
    for (const bool pooled : {true, false}) {
        SCOPED_TRACE(pooled ? "pooled" : "standalone");
        FarVolumeGlDriver driver({pooled ? 65536u : 0u, pooled ? 32768u : 0u, 4, true});
        const auto tile = UploadFarVolumeGpu(sheet(false), driver);
        ASSERT_TRUE(tile);
        const auto& allocation = dynamic_cast<const FarVolumeGlAllocation&>(*tile);
        ASSERT_EQ(allocation.pooled(), pooled);
        GLuint vao = allocation.native_vao();
        if (pooled) {
            // The pool VAO is private; an owned draw leaves it bound.
            ASSERT_TRUE(driver.BindLiveOwnership({}));
            ASSERT_TRUE(DrawFarVolumeGpu(*tile, driver));
            GLint bound = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound);
            vao = static_cast<GLuint>(bound);
        }
        expect_direct_fetch(vao);
        driver.UnbindLiveOwnership();
    }
}

TEST(RhiMigration, FarRecordLadderSeams) {
    luminumbra_shieldrt::HiddenGlContext context("Far records");
    if (!context.ready())
        GTEST_SKIP() << context.error();
    using luminumbra_shieldrt::GlString;
    MigrationCapture capture(GlString(GL_RENDERER), GlString(GL_VERSION));
    Ladder probe;
    {
        Target target;
        legacy(capture, probe.draws);
    }
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader shader((root / "g_buffer.vert").string().c_str(),
                  (root / "g_buffer.frag").string().c_str(),
                  {},
                  {"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    probe.init(shader);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    probe.read(capture, "off", false, false);
    probe.run(capture, true);
    probe.run(capture, false);
    capture.finish(probe.draws, 0, "negative-seam-ranges-clip-offset-restored", glGetError());
}
} // namespace
} // namespace Luminumbra::TestSupport::Far
