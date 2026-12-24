#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "rendering/AttributedGl.h"
#include "rendering/Mesh.h"
#include "rendering/Shader.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_migration_capture.h"
#include "rhi_program_probe.h"

#include <array>
#include <fstream>
#include <optional>
#include <type_traits>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::ScopedTempFile;
using Rhi::Gl::Resources;
static_assert(!std::is_copy_constructible_v<Mesh>);
static_assert(std::is_nothrow_move_constructible_v<Rhi::SceneGeometry>);
static_assert(!std::is_copy_constructible_v<Rhi::SceneGeometry>);
static_assert(std::is_nothrow_move_constructible_v<Rhi::SceneCommands>);
static_assert(!std::is_copy_constructible_v<Rhi::SceneCommands>);
constexpr unsigned width = 16, height = 12;
const std::vector<Vertex> vertices{
    {{-.75f, -.75f, .625f}, {0, 0, 1}, {0, 0}},
    {{.75f, -.75f, .625f}, {0, 0, 1}, {1, 0}},
    {{0, .75f, .625f}, {0, 0, 1}, {.5f, 1}},
};
const std::vector<unsigned> indices{2, 0, 1};

template<class T>
void write_record(std::ofstream& stream, const T& record) {
    stream.write(reinterpret_cast<const char*>(&record), sizeof(record));
}

std::unique_ptr<Mesh> load(bool skin) {
    namespace anim = luminumbra::animation;
    ScopedTempFile file("mesh-", ".lmesh");
    std::ofstream stream(file.Path(), std::ios::binary);
    if (skin) {
        anim::Lms2Header header;
        header.vertexCount = 3;
        header.indexCount = 3;
        header.jointCount = 2;
        header.boundingSphere[3] = 2;
        write_record(stream, header);
        for (const auto& v : vertices)
            write_record(stream, SkinnedVertex{v.pos, v.norm, v.uv, {1, 0, 0, 0}, {64, 191, 0, 0}});
    } else {
        write_record(stream, std::array<unsigned, 3>{0x48534d4c, 3, 3});
        write_record(stream, std::array<float, 4>{0, 0, 0, 2});
        for (const auto& v : vertices)
            write_record(stream, v);
    }
    for (auto index : indices)
        write_record(stream, index);
    if (skin) {
        write_record(stream, anim::Lms2Joint{});
        write_record(stream, anim::Lms2Joint{.nameHash = 1, .parentIndex = 0});
    }
    stream.close();
    const auto path = file.Path().string();
    return skin ? MeshLoader::LoadSkinned(path) : MeshLoader::Load(path);
}

struct Pixels {
    std::array<unsigned char, width * height * 4> color{};
    std::array<float, width * height> depth{};
    bool operator==(const Pixels&) const = default;
};

Pixels read_pixels() {
    Pixels pixels;
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.color.data());
    glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, pixels.depth.data());
    return pixels;
}

// Deny just the element allocation, after a real VAO and vertex upload.
// Count actual releases, including duplicate deletes that glIsBuffer misses.
struct FailedUpload {
    inline static PFNGLNAMEDBUFFERDATAPROC store;
    inline static PFNGLDELETEBUFFERSPROC delete_buffers;
    inline static PFNGLDELETEVERTEXARRAYSPROC delete_arrays;
    inline static unsigned uploads, arrays;
    inline static std::array<GLuint, 2> allocated;
    inline static std::array<unsigned, 2> releases;

    static void APIENTRY upload(GLuint name, GLsizeiptr size, const void* data, GLenum usage) {
        if (uploads < allocated.size())
            allocated[uploads] = name;
        if (++uploads == 1)
            store(name, size, data, usage);
    }
    static void APIENTRY release_buffers(GLsizei count, const GLuint* names) {
        for (GLsizei i = 0; i < count; ++i)
            for (std::size_t j = 0; j < allocated.size(); ++j)
                if (names[i] == allocated[j])
                    ++releases[j];
        delete_buffers(count, names);
    }
    static void APIENTRY release_arrays(GLsizei count, const GLuint* names) {
        arrays += static_cast<unsigned>(count);
        delete_arrays(count, names);
    }

    FailedUpload() {
        uploads = arrays = 0;
        allocated = {};
        releases = {};
        store = std::exchange(glNamedBufferData, upload);
        delete_buffers = std::exchange(glDeleteBuffers, release_buffers);
        delete_arrays = std::exchange(glDeleteVertexArrays, release_arrays);
    }
    ~FailedUpload() {
        glNamedBufferData = store;
        glDeleteBuffers = delete_buffers;
        glDeleteVertexArrays = delete_arrays;
    }
};

void adoption_controls() {
    MeshPayload payload;
    payload.indices = indices;
    payload.jointCount = 2;
    for (const auto& v : vertices)
        payload.skinnedVertices.push_back({v.pos, v.norm, v.uv, {1, 0, 0, 0}, {64, 191, 0, 0}});
    payload.skinnedVertices.front().weights[0] = 63;
    EXPECT_FALSE(MeshLoader::Adopt(payload));
    payload.skinnedVertices.front().weights[0] = 64;
    payload.skinnedVertices.front().joints[0] = 2;
    EXPECT_FALSE(MeshLoader::Adopt(payload));
    payload.skinnedVertices.front().joints[0] = 1;
    EXPECT_FALSE(MeshLoader::CreateFromArrays(vertices, {0, 1, 3}));
    FailedUpload fault;
    EXPECT_FALSE(MeshLoader::Adopt(payload));
    EXPECT_EQ(fault.uploads, 2u);
    EXPECT_NE(fault.allocated[0], fault.allocated[1]);
    EXPECT_EQ(fault.releases, (std::array<unsigned, 2>{1, 1}));
    EXPECT_EQ(fault.arrays, 1u);
}

void range_controls(Rhi::SceneDraw draw, GLuint fbo, const Pixels& expected) {
    auto& encoder = Rhi::current_device().graphics();
    const auto accepted = [&](auto range, unsigned expected_primitives) {
        draw.range = range;
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint query = 0, primitives = 0;
        glGenQueries(1, &query);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        EXPECT_TRUE(encoder.draw_scene(draw));
        glEndQuery(GL_PRIMITIVES_GENERATED);
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
        glDeleteQueries(1, &query);
        EXPECT_EQ(primitives, expected_primitives);
        EXPECT_EQ(read_pixels(), expected);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    };
    draw.target.destination = Rhi::SceneDestination::Inherited;
    accepted(Rhi::ArrayRange{3, 2}, 2);
    accepted(Rhi::IndexedRange{3, 3}, 3);
    const auto original = draw.geometry;
    auto padded = vertices;
    padded.insert(padded.begin(), Vertex{});
    const std::array elements{0u, 0u, 0u, 2u, 0u, 1u};
    auto offset_mesh = Rhi::SceneGeometry::upload(padded, elements);
    draw.geometry = offset_mesh.handle();
    accepted(Rhi::ArrayRange{3, 1, 1}, 1);
    accepted(Rhi::IndexedRange{3, 1, 3, 1}, 1);
    draw.geometry = original;
    const std::array arrays{Rhi::ArrayRange{3}, Rhi::ArrayRange{3, 2}};
    const std::array indexed{
        Rhi::IndexedRange{3}, Rhi::IndexedRange{3, 2}, Rhi::IndexedRange{3, 3}};
    auto a = Rhi::SceneCommands::upload(draw.geometry, arrays);
    auto b = Rhi::SceneCommands::upload(draw.geometry, indexed);
    ASSERT_TRUE(a.handle());
    ASSERT_TRUE(b.handle());
    const Rhi::IndirectRange indirect{b.handle(), Rhi::SceneIndexing::Indexed, 0, 2, 40};
    accepted(Rhi::IndirectRange{a.handle(), Rhi::SceneIndexing::Arrays, 16, 1}, 2);
    accepted(indirect, 4);
    const std::array overrun{Rhi::IndexedRange{3, 1, 1}};
    EXPECT_FALSE(Rhi::SceneCommands::upload(draw.geometry, overrun).handle());

    // Seed unusual bindings. A refusal may not bind, write parameters or draw.
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(1, 2, 3, 4);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glActiveTexture(GL_TEXTURE5);
    AttributedGl::UseProgram(glUseProgram, 0u);
    unsigned writes = 0;
    const auto write = [&](Rhi::ProgramHandle) {
        ++writes;
    };
    draw.write = Rhi::ParameterWriter(write);
    const auto reject = [&](const Rhi::SceneDraw& invalid) {
        EXPECT_FALSE(encoder.draw_scene(invalid));
        EXPECT_EQ(writes, 0u);
        GLint value = -1;
        for (const auto key : {GL_CURRENT_PROGRAM,
                               GL_VERTEX_ARRAY_BINDING,
                               GL_DRAW_FRAMEBUFFER_BINDING,
                               GL_DRAW_INDIRECT_BUFFER_BINDING}) {
            glGetIntegerv(static_cast<GLenum>(key), &value);
            EXPECT_EQ(value, 0);
        }
        glGetIntegerv(GL_ACTIVE_TEXTURE, &value);
        EXPECT_EQ(value, GL_TEXTURE5);
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 3, 4}));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    reject(draw); // Inherited framebuffer/viewport differ.
    draw.target.destination = Rhi::SceneDestination::Offscreen;
    auto bad = draw;
    bad.range = Rhi::IndexedRange{3, 1, 1};
    reject(bad);
    bad.range = Rhi::IndexedRange{3, 1, 0, -1};
    reject(bad);
    bad.range = Rhi::ArrayRange{3, 1, 1};
    reject(bad);
    bad.range = Rhi::ArrayRange{3, 0};
    reject(bad);
    for (const auto range : {Rhi::IndirectRange{b.handle(), Rhi::SceneIndexing::Indexed, 0, 0},
                             Rhi::IndirectRange{b.handle(), Rhi::SceneIndexing::Indexed, 0, 4},
                             Rhi::IndirectRange{b.handle(), Rhi::SceneIndexing::Indexed, 0, 2, 16},
                             Rhi::IndirectRange{b.handle(), Rhi::SceneIndexing::Indexed, 4, 1},
                             Rhi::IndirectRange{b.handle(), Rhi::SceneIndexing::Arrays, 0, 1}}) {
        bad.range = range;
        reject(bad);
    }
    bad.range = indirect;
    bad.geometry = offset_mesh.handle();
    reject(bad);
    b = {};
    reject(draw); // Stale argument buffer.
    draw.range = Rhi::IndexedRange{3};
    Rhi::GeometryHandle retired;
    Rhi::Gl::MeshNames aliases{};
    std::optional<Rhi::SceneGeometry> moved;
    {
        auto other = Rhi::SceneGeometry::upload(vertices, indices);
        retired = other.handle();
        aliases = Resources::mesh_names(retired);
        moved.emplace(std::move(other));
        // The moved-from owner is destroyed here and must not retire the geometry.
    }
    EXPECT_TRUE(moved->handle() == retired);
    EXPECT_TRUE(glIsVertexArray(aliases.vao));
    *moved = {};
    EXPECT_FALSE(glIsVertexArray(aliases.vao));
    EXPECT_FALSE(glIsBuffer(aliases.vbo));
    EXPECT_FALSE(glIsBuffer(aliases.ebo));
    auto replacement = Rhi::SceneGeometry::upload(vertices, indices);
    ASSERT_TRUE(replacement.handle());
    auto wrong = draw;
    wrong.geometry = retired;
    reject(wrong);
    RenderResourceRegistry foreign;
    wrong.geometry =
        Resources::import_geometry(foreign, "foreign", Resources::mesh_names(draw.geometry).vao);
    reject(wrong);
    wrong.geometry = draw.geometry;
    wrong.target.framebuffer = Resources::import_target(foreign, "foreign", fbo);
    reject(wrong);
    wrong.target.framebuffer = {};
    reject(wrong);
    wrong.target = draw.target;
    ++wrong.target.extent.width;
    reject(wrong);
    wrong.target = draw.target;
    const std::array ids{Rhi::SceneColor::Uint};
    wrong.target.colors = ids;
    reject(wrong);
    wrong.target = draw.target;
    wrong.target.destination = Rhi::SceneDestination::Window;
    reject(wrong);
}

TEST(RhiMigration, MeshStrideAndRetirement) {
    luminumbra_shieldrt::HiddenGlContext context("mesh");
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                                      luminumbra_shieldrt::GlString(GL_VERSION));
    ScopedTempFile vs("mesh-", ".vert"), fs("mesh-", ".frag");
    std::ofstream(vs.Path()) << R"(#version 450 core
layout(location=0) in vec3 pos;
layout(location=1) in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=3) in uvec4 joints;
layout(location=4) in vec4 weights;
uniform int skin;
out vec3 tint;
void main() {
    gl_Position = vec4(pos, 1);
    tint = skin != 0 ? vec3(weights.xy, float(joints.x)) : vec3(uv, normal.z);
})";
    std::ofstream(fs.Path()) << R"(#version 450 core
in vec3 tint;
layout(location=0) out vec4 color;
uniform sampler2D source;
void main() { color = vec4(tint, texelFetch(source, ivec2(0), 0).r); })";
    Shader shader(vs.Path().string().c_str(), fs.Path().string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    ASSERT_TRUE(shader.ValidateLayout({"mesh", {{"source", SamplerType::Sampler2D}}, {}, {}}));

    GLuint fbo = 0;
    std::array<GLuint, 3> images{};
    glCreateTextures(GL_TEXTURE_2D, 3, images.data());
    const auto [color, depth, source] = images;
    glTextureStorage2D(color, 1, GL_RGBA8, width, height);
    glTextureStorage2D(depth, 1, GL_DEPTH_COMPONENT32F, width, height);
    glTextureStorage2D(source, 1, GL_R8, 1, 1);
    constexpr unsigned char alpha = 201;
    glClearTexImage(source, 0, GL_RED, GL_UNSIGNED_BYTE, &alpha);
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
    glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glDisable(GL_DITHER);
    glViewport(0, 0, width, height);
    glClearDepth(0);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const auto off = read_pixels();
    unsigned draws = 0;
    std::array<std::unique_ptr<Mesh>, 3> meshes{
        load(false), load(true), MeshLoader::CreateFromArrays(vertices, indices)};
    RenderResourceRegistry registry;
    const auto target = Resources::import_target(registry, "mesh", fbo);
    const auto sample = Resources::import_texture(registry, "source", source);
    std::array textures{
        Rhi::SampledTexture{"source", sample, Rhi::ViewDimension::Image2D, false, 3}};
    Pixels first;
    for (unsigned i = 0; i < meshes.size(); ++i) {
        const auto& mesh = meshes[i];
        const bool skin = i == 1;
        const std::string label = skin ? "lms2" : i == 0 ? "lmsh" : "generated";
        SCOPED_TRACE(label);
        ASSERT_TRUE(mesh);
        ASSERT_EQ(mesh->indexCount, 3u);
        ASSERT_EQ(mesh->jointCount, skin ? 2u : 0u);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        const auto write = [&](Rhi::ProgramHandle program) {
            Rhi::set_uniform(program, "skin", skin ? 1 : 0);
        };
        Rhi::SceneDraw draw{skin ? HistoryClass::Skinned : HistoryClass::Rigid,
                            registry,
                            shader.handle(),
                            mesh->geometry(),
                            {target, {width, height}},
                            Rhi::IndexedRange{mesh->indexCount}};
        draw.raster.cull = Rhi::Cull::None;
        draw.textures = textures;
        draw.write = Rhi::ParameterWriter(write);
        ASSERT_TRUE(Rhi::current_device().graphics().draw_scene(draw));
        ++draws;
        auto pixels = read_pixels();
        EXPECT_NE(pixels.color, off.color);
        EXPECT_NE(pixels.depth, off.depth);
        constexpr auto center = width * (height / 2) + width / 2;
        EXPECT_EQ(pixels.depth[center], .625f);
        EXPECT_EQ(pixels.depth[0], 0.f);
        EXPECT_EQ(pixels.color[4 * center + 3], alpha);
        if (skin) {
            EXPECT_EQ(pixels.color[4 * center], 64);
            EXPECT_EQ(pixels.color[4 * center + 1], 191);
            EXPECT_EQ(pixels.color[4 * center + 2], 255);
            EXPECT_NE(first.color, pixels.color);
        } else if (i == 0)
            first = pixels;
        else
            EXPECT_EQ(first, pixels);
        capture.plane(label + "_color",
                      width,
                      height,
                      "RGBA8",
                      width * 4,
                      std::as_bytes(std::span(pixels.color)));
        capture.plane(label + "_depth",
                      width,
                      height,
                      "D32F",
                      width * sizeof(float),
                      std::as_bytes(std::span(pixels.depth)));
    }
    GLint active = 0, array = -1, bound_target = 0, program = 0, func = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &array);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound_target);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_DEPTH_FUNC, &func);
    EXPECT_EQ(active, GL_TEXTURE0);
    EXPECT_EQ(array, 0);
    EXPECT_EQ(static_cast<unsigned>(bound_target), fbo);
    EXPECT_EQ(static_cast<unsigned>(program), RenderProbe::Program(shader.handle()));
    EXPECT_EQ(func, GL_GREATER);
    EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
    EXPECT_FALSE(glIsEnabled(GL_BLEND));
    capture.finish(draws, 0, "mesh/fbo/greater/no-cull/no-blend/vao0/unit0", glGetError());
    const std::array parameters{Rhi::Parameter{"skin", 0}};
    Rhi::SceneDraw probe{HistoryClass::Rigid,
                         registry,
                         shader.handle(),
                         meshes.front()->geometry(),
                         {target, {width, height}},
                         Rhi::IndexedRange{3}};
    probe.raster.cull = Rhi::Cull::None;
    probe.textures = textures;
    probe.parameters = parameters;
    shader.setInt("skin", 1); // The parameter span must restore the unskinned branch.
    range_controls(probe, fbo, first);
    adoption_controls();
    for (auto image : {color, depth}) {
        textures.front().texture = Resources::import_texture(registry, "alias", image);
        EXPECT_FALSE(Rhi::current_device().graphics().draw_scene(probe));
    }
    textures.front().texture = sample;
    ASSERT_TRUE(registry.release(target));
    ASSERT_TRUE(Resources::import_target(registry, "mesh", fbo));
    EXPECT_FALSE(Rhi::current_device().graphics().draw_scene(probe));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(3, images.data());
}
} // namespace
