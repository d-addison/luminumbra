#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "TerrainCullingTestPeer.h"
#include "canopy_fixture.h"
#include "rendering/ImpostorBake.h"
#include "rendering/ImpostorBakePath.h"
#include "rendering/rhi/AtlasBake.h"
#include "rendering/rhi/DebugGroups.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
namespace fs = std::filesystem;

GLint state(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

using Pixel = std::array<u8, 4>;
using Image = std::vector<Pixel>;
constexpr std::array<Pixel, 3> albedo{{{190, 50, 17, 255}, {130, 82, 51, 255}, {31, 203, 63, 255}}};
constexpr std::array<Pixel, 3> normals{
    {{108, 121, 251, 255}, {128, 128, 255, 255}, {153, 129, 249, 255}}};
constexpr std::array<Pixel, 3> surface{{{71, 191, 0, 255}, {86, 179, 0, 255}, {99, 148, 0, 255}}};

struct TreeScene {
    TestSupport::ScopedTempFile output{"atlas-", ".ppm"};
    const fs::path root = output.Path().parent_path();
    const Canopy tree = CanopyTest::Load();
    std::unique_ptr<RenderPipeline> pipeline = std::make_unique<RenderPipeline>();
    TreeBakeMaterials materials;

    TreeScene() {
        const auto layers = [](const auto& values) {
            GLuint texture = 0;
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &texture);
            glTextureStorage3D(texture, 1, GL_RGBA8, 1, 1, 3);
            glTextureSubImage3D(
                texture, 0, 0, 0, 0, 1, 1, 3, GL_RGBA, GL_UNSIGNED_BYTE, values.data());
            return texture;
        };
        materials.albedo = layers(albedo);
        materials.normal = layers(normals);
        materials.surface = layers(surface);
        constexpr std::array files{"stem_0.lmesh", "wood_0.lmesh", "crown_0.lmesh"};
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto key = Canopy::Key(i);
            fs::create_directories((root / key).parent_path());
            fs::copy_file(CanopyTest::directory / files[i], root / key);
            const int layer = static_cast<int>(i);
            materials.parts[i] = {.albedoLayer = layer,
                                  .normalLayer = 2 - layer,
                                  .surfaceLayer = layer,
                                  .alphaTest = i == 2,
                                  .doubleSided = i != 0};
            TerrainCullingTestPeer::TreeMaterial(*pipeline,
                                                 key,
                                                 materials.parts[i],
                                                 materials.albedo,
                                                 materials.normal,
                                                 materials.surface);
        }
    }
};

struct Caller {
    std::array<GLuint, 2> targets{};
    std::array<GLuint, 3> buffers{}, arrays{}, samplers{};
    GLuint vao = 0, depth = 0, program = 0;
    static constexpr auto names = std::to_array<GLenum>({GL_PACK_ALIGNMENT,
                                                         GL_PACK_ROW_LENGTH,
                                                         GL_PACK_SKIP_ROWS,
                                                         GL_PACK_SKIP_PIXELS,
                                                         GL_PACK_IMAGE_HEIGHT,
                                                         GL_PACK_SKIP_IMAGES,
                                                         GL_PACK_SWAP_BYTES,
                                                         GL_PACK_LSB_FIRST});
    static constexpr auto values = std::to_array<GLint>({8, 9, 3, 2, 7, 1, 1, 1});

    Caller() {
        const char* fragment = "#version 450 core\nvoid main() {}";
        program = glCreateShaderProgramv(GL_FRAGMENT_SHADER, 1, &fragment);
        glUseProgram(program);
        glCreateFramebuffers(2, targets.data());
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targets[0]);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, targets[1]);
        glCreateRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glCreateVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glCreateBuffers(3, buffers.data());
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffers[1]);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffers[2]);
        for (std::size_t i = 0; i < names.size(); ++i)
            glPixelStorei(names[i], values[i]);
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 3, arrays.data());
        glCreateSamplers(3, samplers.data());
        for (GLuint i = 0; i < arrays.size(); ++i) {
            glBindTextureUnit(i, arrays[i]);
            glBindSampler(i, samplers[i]);
        }
        glActiveTexture(GL_TEXTURE4);
        glViewport(3, 2, 7, 9);
        glClipControl(GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_FALSE);
        glClearDepth(.25);
        glClearColor(.125f, .25f, .375f, .5f);
        glEnable(GL_CULL_FACE);
        glEnable(GL_RASTERIZER_DISCARD);
        glEnable(GL_COLOR_LOGIC_OP);
        glEnable(GL_FRAMEBUFFER_SRGB);
        glEnablei(GL_SCISSOR_TEST, 0);
        glEnablei(GL_BLEND, 1);
        glColorMaski(0, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
        glColorMaski(1, GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    }
    void restored() const {
        EXPECT_EQ(state(GL_CURRENT_PROGRAM), static_cast<GLint>(program));
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), static_cast<GLint>(vao));
        EXPECT_EQ(state(GL_RENDERBUFFER_BINDING), static_cast<GLint>(depth));
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(targets[0]));
        EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), static_cast<GLint>(targets[1]));
        EXPECT_EQ(state(GL_ARRAY_BUFFER_BINDING), static_cast<GLint>(buffers[0]));
        EXPECT_EQ(state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(buffers[1]));
        EXPECT_EQ(state(GL_PIXEL_UNPACK_BUFFER_BINDING), static_cast<GLint>(buffers[2]));
        for (std::size_t i = 0; i < names.size(); ++i)
            EXPECT_EQ(state(names[i]), values[i]);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE4);
        for (GLuint i = 0; i < arrays.size(); ++i) {
            GLint name = -1;
            glGetIntegeri_v(GL_TEXTURE_BINDING_2D_ARRAY, i, &name);
            EXPECT_EQ(name, static_cast<GLint>(arrays[i]));
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &name);
            EXPECT_EQ(name, static_cast<GLint>(samplers[i]));
        }
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{3, 2, 7, 9}));
        EXPECT_EQ(state(GL_CLIP_ORIGIN), GL_UPPER_LEFT);
        EXPECT_EQ(state(GL_CLIP_DEPTH_MODE), GL_NEGATIVE_ONE_TO_ONE);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_LEQUAL);
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_FALSE);
        GLfloat clear = 0;
        glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clear);
        EXPECT_EQ(clear, .25f);
        std::array<GLfloat, 4> color{};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, color.data());
        EXPECT_EQ(color, (std::array<GLfloat, 4>{.125f, .25f, .375f, .5f}));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_TRUE(glIsEnabled(GL_RASTERIZER_DISCARD));
        EXPECT_TRUE(glIsEnabled(GL_COLOR_LOGIC_OP));
        EXPECT_TRUE(glIsEnabled(GL_FRAMEBUFFER_SRGB));
        EXPECT_TRUE(glIsEnabledi(GL_SCISSOR_TEST, 0));
        for (GLuint i : {0u, 1u}) {
            EXPECT_EQ(glIsEnabledi(GL_BLEND, i), i);
            Pixel mask{};
            glGetBooleani_v(GL_COLOR_WRITEMASK, i, mask.data());
            EXPECT_EQ(mask, (i ? Pixel{1, 0, 1, 0} : Pixel{0, 1, 0, 1}));
        }
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    ~Caller() {
        glUseProgram(0);
        glDeleteProgram(program);
        glDeleteFramebuffers(2, targets.data());
        glDeleteRenderbuffers(1, &depth);
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(3, buffers.data());
        glDeleteSamplers(3, samplers.data());
        glDeleteTextures(3, arrays.data());
        for (std::size_t i = 0; i < names.size(); ++i)
            glPixelStorei(names[i], i ? 0 : 4);
        glDisable(GL_RASTERIZER_DISCARD);
        glDisable(GL_COLOR_LOGIC_OP);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glDisable(GL_CULL_FACE);
        glDisablei(GL_SCISSOR_TEST, 0);
        glDisablei(GL_BLEND, 1);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDepthMask(GL_TRUE);
    }
};

template<class T>
void plane(MigrationCapture& capture,
           const std::string& name,
           unsigned side,
           const char* format,
           const std::vector<T>& data) {
    const auto bytes = std::as_bytes(std::span(data));
    capture.plane(name, side, side, format, bytes.size() / side, bytes);
}

struct TileSet {
    GLuint fbo = 0, color = 0, normal = 0, depth = 0, program = 0;
    std::array<GLuint, 3> vaos{};
    unsigned draws = 0, triangles = 0;
    bool color_deleted = false, normal_deleted = false;
    Image colors, normals;
    std::vector<float> depths;

    void
    check(MigrationCapture& capture, const std::string& name, unsigned side, bool retained) const {
        SCOPED_TRACE(name);
        EXPECT_FALSE(glIsFramebuffer(fbo));
        EXPECT_FALSE(glIsRenderbuffer(depth));
        EXPECT_FALSE(glIsProgram(program));
        for (auto vao : vaos)
            EXPECT_FALSE(glIsVertexArray(vao));
        EXPECT_EQ(color_deleted, !retained);
        EXPECT_EQ(normal_deleted, !retained);
        if (retained) {
            EXPECT_TRUE(glIsTexture(color));
            EXPECT_TRUE(glIsTexture(normal));
        }
        ASSERT_EQ(colors.size(), side * side);
        ASSERT_EQ(normals.size(), colors.size());
        ASSERT_EQ(depths.size(), colors.size());
        plane(capture, name + "_albedo", side, "RGBA8", colors);
        plane(capture, name + "_normal", side, "RGBA8", normals);
        plane(capture, name + "_depth", side, "D32F", depths);
        std::array<unsigned, 3> visible{};
        for (std::size_t i = 0; i < colors.size(); ++i) {
            if (!colors[i][3]) {
                ASSERT_EQ(colors[i], Pixel{});
                ASSERT_EQ(normals[i], Pixel{});
                ASSERT_EQ(depths[i], 0.f);
                continue;
            }
            const auto role = std::ranges::find(albedo, colors[i]);
            ASSERT_NE(role, albedo.end()) << "albedo MRT at " << i;
            const auto index = static_cast<std::size_t>(role - albedo.begin());
            ++visible[index];
            ASSERT_EQ(normals[i][2], surface[index][1]);
            ASSERT_EQ(normals[i][3], surface[index][0]);
            ASSERT_GT(depths[i], 0.f);
        }
        EXPECT_GT(visible[0], 0u);
        EXPECT_GT(visible[1], 0u);
        EXPECT_EQ(visible[2] == 0, name == "cutout");
    }
};

// Read the private depth attachment while it is still live, alongside the
// production DSA read. Suppress one complete tile or withhold completeness
// on demand, without substituting a synthetic image for any attachment.
struct BakeProbe {
    static inline BakeProbe* active = nullptr;
    PFNGLDRAWELEMENTSPROC draw = glDrawElements;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC check = glCheckFramebufferStatus;
    PFNGLGETTEXTUREIMAGEPROC read = glGetTextureImage;
    PFNGLLINKPROGRAMPROC link = glLinkProgram;
    PFNGLCREATEBUFFERSPROC create = glCreateBuffers;
    PFNGLDELETETEXTURESPROC destroy = glDeleteTextures;
    std::vector<GLuint> buffers, programs;
    std::vector<TileSet> sets;
    unsigned draws = 0;
    bool empty = false, incomplete = false;
    int grid = 4, tile = 128;

    static void APIENTRY linked(GLuint name) {
        active->programs.push_back(name);
        active->link(name);
    }
    static void APIENTRY created(GLsizei count, GLuint* names) {
        active->create(count, names);
        active->buffers.insert(active->buffers.end(), names, names + count);
    }
    // GL can recycle names at the next LOD. Verify retirement at deletion.
    static void APIENTRY deleted(GLsizei count, const GLuint* names) {
        auto& p = *active;
        p.destroy(count, names);
        for (GLsizei i = 0; i < count; ++i) {
            const auto name = names[i];
            EXPECT_FALSE(glIsTexture(name));
            for (auto it = p.sets.rbegin(); it != p.sets.rend(); ++it) {
                if (name == it->color || name == it->normal) {
                    auto& flag = name == it->color ? it->color_deleted : it->normal_deleted;
                    EXPECT_FALSE(flag);
                    flag = true;
                    break;
                }
            }
        }
    }
    static GLenum APIENTRY status(GLenum target) {
        auto& p = *active;
        const auto result = p.check(target);
        EXPECT_EQ(result, GL_FRAMEBUFFER_COMPLETE);
        auto& set = p.sets.emplace_back();
        set.fbo = static_cast<GLuint>(state(GL_DRAW_FRAMEBUFFER_BINDING));
        const auto attachment = [&](GLenum point) {
            GLint name = 0;
            glGetNamedFramebufferAttachmentParameteriv(
                set.fbo, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
            return static_cast<GLuint>(name);
        };
        set.color = attachment(GL_COLOR_ATTACHMENT0);
        set.normal = attachment(GL_COLOR_ATTACHMENT1);
        set.depth = attachment(GL_DEPTH_ATTACHMENT);
        return p.incomplete ? GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT : result;
    }
    static void APIENTRY elements(GLenum mode, GLsizei count, GLenum type, const void* offset) {
        auto& p = *active;
        auto& set = p.sets.back();
        const auto role = set.draws % 3;
        const int cell = static_cast<int>(set.draws / 3);
        set.vaos[role] = static_cast<GLuint>(state(GL_VERTEX_ARRAY_BINDING));
        set.program = static_cast<GLuint>(state(GL_CURRENT_PROGRAM));
        GLint layer = -1;
        glGetUniformiv(set.program, glGetUniformLocation(set.program, "uLayer"), &layer);
        EXPECT_EQ(layer, static_cast<GLint>(role));
        glGetUniformiv(set.program, glGetUniformLocation(set.program, "uNormalLayer"), &layer);
        EXPECT_EQ(layer, 2 - static_cast<GLint>(role));
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(
            viewport,
            (std::array<GLint, 4>{cell % p.grid * p.tile, cell / p.grid * p.tile, p.tile, p.tile}));
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_EQ(type, GL_UNSIGNED_INT);
        EXPECT_GT(count, 0);
        EXPECT_EQ(offset, nullptr);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_FALSE(glIsEnabledi(GL_BLEND, 0));
        EXPECT_FALSE(glIsEnabledi(GL_BLEND, 1));
        if (p.empty && cell == 5)
            glEnable(GL_RASTERIZER_DISCARD);
        p.draw(mode, count, type, offset);
        if (p.empty && cell == 5)
            glDisable(GL_RASTERIZER_DISCARD);
        set.triangles += static_cast<unsigned>(count / 3);
        ++set.draws;
        ++p.draws;
    }
    static void APIENTRY pixels(
        GLuint texture, GLint level, GLenum format, GLenum type, GLsizei bytes, void* destination) {
        auto& p = *active;
        auto& set = p.sets.back();
        EXPECT_EQ(state(GL_PIXEL_PACK_BUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_PACK_ALIGNMENT), 1);
        EXPECT_EQ(state(GL_PACK_SKIP_ROWS), 0);
        EXPECT_EQ(state(GL_PACK_ROW_LENGTH), 0);
        EXPECT_EQ(type, GL_UNSIGNED_BYTE);
        EXPECT_EQ(level, 0);
        const int side = p.grid * p.tile;
        EXPECT_EQ(bytes, side * side * (format == GL_RGB ? 3 : 4));
        p.read(texture, level, format, type, bytes, destination);
        if (format == GL_RGB) {
            EXPECT_EQ(texture, set.normal);
            return;
        }
        EXPECT_EQ(texture, set.color);
        EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), static_cast<GLint>(set.fbo));
        const auto size = static_cast<std::size_t>(side * side);
        set.colors.resize(size);
        std::memcpy(set.colors.data(), destination, size * sizeof(Pixel));
        set.normals.resize(size);
        p.read(set.normal, 0, GL_RGBA, GL_UNSIGNED_BYTE, bytes, set.normals.data());
        set.depths.resize(size);
        glReadPixels(0, 0, side, side, GL_DEPTH_COMPONENT, GL_FLOAT, set.depths.data());
    }
    BakeProbe() {
        active = this;
        glCreateBuffers = created;
        glDeleteTextures = deleted;
        glLinkProgram = linked;
        glDrawElements = elements;
        glCheckFramebufferStatus = status;
        glGetTextureImage = pixels;
    }
    ~BakeProbe() {
        glDeleteTextures = destroy;
        glCreateBuffers = create;
        glLinkProgram = link;
        for (auto buffer : buffers)
            EXPECT_FALSE(glIsBuffer(buffer));
        for (auto program : programs)
            EXPECT_FALSE(glIsProgram(program));
        glDrawElements = draw;
        glCheckFramebufferStatus = check;
        glGetTextureImage = read;
        active = nullptr;
    }
};

void exported(MigrationCapture& capture,
              const TreeScene& scene,
              const TileSet& set,
              unsigned side) {
    const auto& path = scene.output.Path();
    const auto header = "P6\n" + std::to_string(side) + " " + std::to_string(side) + "\n255\n";
    for (const bool normal : {false, true}) {
        const auto ppm = CanopyTest::Read(normal ? ImpostorNormalAtlasPath(path) : path);
        ASSERT_TRUE(ppm.starts_with(header));
        const auto data = std::as_bytes(std::span(ppm)).subspan(header.size());
        ASSERT_EQ(data.size(), set.colors.size() * 3);
        capture.plane(normal ? "ppm_normal" : "ppm_albedo", side, side, "RGB8", side * 3u, data);
        // Both files use raw lower-left row order. Alpha zero is keyed only in RGB.
        constexpr Pixel background{255, 0, 255, 0};
        for (std::size_t i = 0; i < set.colors.size(); ++i) {
            const auto& expected = normal             ? set.normals[i]
                                   : set.colors[i][3] ? set.colors[i]
                                                      : background;
            for (std::size_t channel = 0; channel < 3; ++channel)
                ASSERT_EQ(std::to_integer<u8>(data[3 * i + channel]), expected[channel]) << i;
        }
    }
    const auto coverage = CanopyTest::Read(path.string() + ".json");
    ASSERT_NE(coverage.find("\"tile_coverage\""), std::string::npos);
    capture.plane("coverage",
                  static_cast<unsigned>(coverage.size()),
                  1,
                  "JSON",
                  coverage.size(),
                  std::as_bytes(std::span(coverage)));
}

// Sample both retained textures in a later draw after the intermediate levels,
// export and refused targets have retired. Compare each texel to its source.
void sample_retained(MigrationCapture& capture,
                     const ImpostorAtlasTextures& atlas,
                     const TileSet& set,
                     int side) {
    ASSERT_TRUE(glIsTexture(atlas.albedoTex));
    ASSERT_TRUE(glIsTexture(atlas.normalTex));
    ASSERT_EQ(atlas.albedoTex, set.color);
    ASSERT_EQ(atlas.normalTex, set.normal);
    const char* vertex = R"(#version 450 core
void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1);
})";
    const char* fragment = R"(#version 450 core
layout(binding=0) uniform sampler2D albedo;
layout(binding=1) uniform sampler2D normal;
layout(location=0) out vec4 color;
layout(location=1) out vec4 packedNormal;
void main() {
    color = texelFetch(albedo, ivec2(gl_FragCoord.xy), 0);
    packedNormal = texelFetch(normal, ivec2(gl_FragCoord.xy), 0);
})";
    const auto program = glCreateProgram();
    const auto attach = [program](GLenum stage, const char* source) {
        const auto shader = glCreateShader(stage);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        glAttachShader(program, shader);
        glDeleteShader(shader);
    };
    attach(GL_VERTEX_SHADER, vertex);
    attach(GL_FRAGMENT_SHADER, fragment);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);
    GLuint vao = 0, fbo = 0;
    glCreateVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glCreateFramebuffers(1, &fbo);
    std::array<GLuint, 2> images{};
    glCreateTextures(GL_TEXTURE_2D, 2, images.data());
    constexpr std::array<GLenum, 2> points{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    for (unsigned i : {0u, 1u}) {
        glTextureStorage2D(images[i], 1, GL_RGBA8, side, side);
        glNamedFramebufferTexture(fbo, points[i], images[i], 0);
    }
    glNamedFramebufferDrawBuffers(fbo, 2, points.data());
    ASSERT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, side, side);
    glBindTextureUnit(0, atlas.albedoTex);
    glBindTextureUnit(1, atlas.normalTex);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    for (unsigned i : {0u, 1u}) {
        Image pixels(static_cast<std::size_t>(side * side));
        glGetTextureImage(images[i], 0, GL_RGBA, GL_UNSIGNED_BYTE, side * side * 4, pixels.data());
        EXPECT_EQ(pixels, i ? set.normals : set.colors);
        plane(capture,
              i ? "later_normal" : "later_albedo",
              static_cast<unsigned>(side),
              "RGBA8",
              pixels);
    }
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(2, images.data());
    glDeleteVertexArrays(1, &vao);
}

TEST(RhiMigration, AtlasMrtAndLifetime) {
    luminumbra_shieldrt::HiddenGlContext context("atlas-bake");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    TreeScene scene;
    ImpostorAtlasTextures kept;
    TileSet retained;
    unsigned draws = 0;
    {
        Caller caller;
        BakeProbe probe;
        const auto& tree = scene.tree;
        ASSERT_EQ(tree.grid.gridResolution, probe.grid);
        ASSERT_EQ(tree.grid.tileResolution, probe.tile);
        kept = BakeCanopyAtlas(tree, scene.materials);
        caller.restored();
        ASSERT_TRUE(kept.drawable()) << kept.error;
        ASSERT_EQ(probe.sets.size(), 3u);
        ASSERT_EQ(kept.alpha_coverage.cell_count, 16u);
        EXPECT_GE(kept.min_iou, .90);
        EXPECT_LE(kept.max_switch_pixels, 2.);
        for (std::size_t i = 0; i < 3; ++i) {
            const auto& set = probe.sets[i];
            EXPECT_EQ(set.draws, 48u);
            EXPECT_EQ(set.triangles, 16u * tree.triangles[2 - i]);
            set.check(capture, "lod" + std::to_string(2 - i), 512, i == 2);
            ASSERT_FALSE(testing::Test::HasFatalFailure());
        }
        retained = std::move(probe.sets.back());
        ASSERT_TRUE(glIsTexture(kept.albedoTex));
        ASSERT_TRUE(glIsTexture(kept.normalTex));

        probe.empty = true;
        const auto empty = BakeCanopyAtlas(tree, scene.materials);
        caller.restored();
        EXPECT_FALSE(empty.drawable());
        EXPECT_EQ(empty.albedoTex, 0u);
        EXPECT_EQ(empty.normalTex, 0u);
        EXPECT_EQ(empty.alpha_coverage.state, ImpostorCoverageState::Empty);
        EXPECT_EQ(empty.alpha_coverage.cells[5], 0);
        EXPECT_GT(empty.alpha_coverage.coverage, kImpostorEmptyCoverage);
        ASSERT_EQ(probe.sets.size(), 4u);
        probe.sets.back().check(capture, "empty", 512, false);
        probe.empty = false;
        probe.incomplete = true;
        const auto failed = BakeCanopyAtlas(tree, scene.materials);
        caller.restored();
        EXPECT_FALSE(failed.drawable());
        EXPECT_EQ(failed.error, "impostor atlas FBO incomplete");
        EXPECT_EQ(failed.albedoTex, 0u);
        EXPECT_EQ(failed.normalTex, 0u);
        ASSERT_EQ(probe.sets.size(), 5u);
        const auto& refused = probe.sets.back();
        EXPECT_EQ(refused.draws, 0u);
        EXPECT_FALSE(glIsFramebuffer(refused.fbo));
        EXPECT_FALSE(glIsRenderbuffer(refused.depth));
        EXPECT_FALSE(glIsTexture(refused.color));
        EXPECT_FALSE(glIsTexture(refused.normal));
        ASSERT_EQ(probe.programs.size(), 5u);
        EXPECT_FALSE(glIsProgram(probe.programs.back()));
        for (auto buffer : probe.buffers)
            EXPECT_FALSE(glIsBuffer(buffer));
        probe.incomplete = false;

        // Exercise both file-backed paths with a different, odd RGB row length.
        probe.grid = 3;
        probe.tile = 49;
        const OctaImpostorGrid grid{probe.grid, probe.tile};
        const auto root = scene.root.string();
        const auto runtime = BakeTreeImpostorAtlasToTextures(root, *scene.pipeline, grid);
        caller.restored();
        ASSERT_TRUE(runtime.drawable()) << runtime.error;
        ASSERT_EQ(probe.sets.size(), 6u);
        probe.sets.back().check(capture, "runtime", 147, true);
        EXPECT_EQ(probe.sets.back().color, runtime.albedoTex);
        EXPECT_EQ(probe.sets.back().normal, runtime.normalTex);
        const auto disk =
            BakeTreeImpostorAtlas(scene.output.Path().string(), root, *scene.pipeline, grid);
        caller.restored();
        ASSERT_TRUE(disk.ok) << disk.error;
        ASSERT_EQ(probe.sets.size(), 7u);
        probe.sets.back().check(capture, "export", 147, false);
        ASSERT_EQ(probe.sets[5].colors, probe.sets[6].colors);
        ASSERT_EQ(probe.sets[5].normals, probe.sets[6].normals);
        exported(capture, scene, probe.sets.back(), 147);
        DeleteImpostorTextures(runtime.albedoTex, runtime.normalTex);
        EXPECT_FALSE(glIsTexture(runtime.albedoTex));
        EXPECT_FALSE(glIsTexture(runtime.normalTex));
        // A real alpha-tested material change drops only the crown. It passes
        // the nonempty check but must unwind on the independent view check.
        probe.grid = tree.grid.gridResolution;
        probe.tile = tree.grid.tileResolution;
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glClearTexSubImage(
            scene.materials.albedo, 0, 0, 0, 2, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, caller.buffers[2]);
        const auto cutout = BakeCanopyAtlas(tree, scene.materials);
        caller.restored();
        EXPECT_FALSE(cutout.drawable());
        EXPECT_NE(cutout.error.find("silhouette"), std::string::npos) << cutout.error;
        EXPECT_LT(cutout.alpha_coverage.coverage, kept.alpha_coverage.coverage);
        ASSERT_EQ(probe.sets.size(), 8u);
        probe.sets.back().check(capture, "cutout", 512, false);
        draws = probe.draws;
    }
    ASSERT_EQ(draws, 5u * 48 + 2u * 27);
    sample_retained(capture, kept, retained, 512);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    DeleteImpostorTextures(kept.albedoTex, kept.normalTex);
    EXPECT_FALSE(glIsTexture(kept.albedoTex));
    EXPECT_FALSE(glIsTexture(kept.normalTex));
    EXPECT_TRUE(glIsTexture(scene.materials.albedo));
    EXPECT_TRUE(glIsTexture(scene.materials.normal));
    EXPECT_TRUE(glIsTexture(scene.materials.surface));
    capture.finish(draws + 1,
                   0,
                   "lod2/1/0/empty/incomplete/runtime/export/cutout/sample/caller-restored",
                   glGetError());
}

TEST(AtlasBake, RejectsStaleMaterialsBadRangesAndShortStorageBeforeUpload) {
    luminumbra_shieldrt::HiddenGlContext context("atlas-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    TreeScene scene;
    RenderResourceRegistry resources;
    const auto inputs = Rhi::atlas_inputs(resources, scene.materials);
    const std::array views{Mat4(1)};
    std::array<u8, 16> bytes{};
    Rhi::AtlasBake command{resources, inputs, {}, 1, 2, views, bytes};
    for (std::size_t i = 0; i < command.parts.size(); ++i) {
        const auto& mesh = scene.tree.meshes[0][i];
        command.parts[i] = {mesh.vertices, mesh.indices, 0, 0, true, false};
    }
    Caller caller;
    BakeProbe probe;
    const auto reject = [&](const Rhi::AtlasBake& bad) {
        std::string error;
        EXPECT_FALSE(Rhi::current_device().graphics().bake_atlas(bad, error));
        EXPECT_EQ(error, "invalid impostor atlas input");
        EXPECT_TRUE(probe.sets.empty());
        EXPECT_TRUE(probe.buffers.empty());
        EXPECT_TRUE(probe.programs.empty());
        EXPECT_EQ(probe.draws, 0u);
        caller.restored();
    };
    auto short_read = command;
    short_read.rgba = short_read.rgba.first(bytes.size() - 1);
    reject(short_read);
    auto incomplete = command;
    incomplete.views = {};
    reject(incomplete);
    auto short_mesh = command;
    short_mesh.parts.front().indices = short_mesh.parts.front().indices.first(2);
    reject(short_mesh);
    auto out_of_range = command;
    ++out_of_range.grid;
    reject(out_of_range);
    auto invalid = command;
    invalid.parts[2].normal_layer = 3;
    reject(invalid);
    const std::array indices{0u, 1u, static_cast<u32>(invalid.parts[2].vertices.size())};
    invalid.parts[2].normal_layer = 0;
    invalid.parts[2].indices = indices;
    reject(invalid);
    RenderResourceRegistry foreign;
    auto wrong_device = command;
    wrong_device.inputs = Rhi::atlas_inputs(foreign, scene.materials);
    reject(wrong_device);
    auto replacement = scene.materials;
    replacement.albedo = replacement.normal;
    Rhi::atlas_inputs(resources, replacement);
    reject(command);
    std::array<GLuint, 2> wrong_images{};
    glCreateTextures(GL_TEXTURE_2D, 1, &wrong_images[0]);
    glTextureStorage2D(wrong_images[0], 1, GL_RGBA8, 1, 1);
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &wrong_images[1]);
    glTextureStorage3D(wrong_images[1], 1, GL_R32UI, 1, 1, 1);
    for (auto texture : wrong_images) {
        replacement.normal = texture;
        auto wrong_image = command;
        wrong_image.inputs = Rhi::atlas_inputs(resources, replacement);
        reject(wrong_image);
    }
    glDeleteTextures(2, wrong_images.data());
}

} // namespace
