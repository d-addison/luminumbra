#include "rendering/rhi/diligent/DeviceProbe.h"
#include "rendering/rhi/diligent/VulkanGlsl.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

// Pure rules of the Vulkan backend. Needs no GPU, driver or Diligent build.
namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Rhi::DiligentBackend;

const std::string vertex = R"(#version 450 core
layout (location = 0) in vec3 aPos;
uniform float u_shared = 2.0;
out vec2 TexCoords;
flat out int Layer;
void main() {
    TexCoords = aPos.xy * u_shared;
    gl_Position = vec4(aPos, 1.0);
}
)";

std::string fragment(const std::string& declarations) {
    return "#version 450 core\n" + declarations +
           "\nin vec2 TexCoords;\nout vec4 FragColor;\nvoid main() { FragColor = vec4(1); }\n";
}

std::string refusal(const std::string& declarations) {
    std::string error;
    EXPECT_FALSE(to_vulkan(vertex, fragment(declarations), error)) << declarations;
    EXPECT_FALSE(error.empty());
    return error;
}

template<class T>
T value(const VulkanProgram& program, const char* name, std::size_t index = 0) {
    const auto* field = program.uniform(name);
    EXPECT_NE(field, nullptr) << name;
    T result{};
    if (field)
        std::memcpy(&result, program.defaults.data() + field->offset + index * 4, sizeof(T));
    return result;
}

TEST(VulkanGlslRewrite, ReadsAnArraySizeMadeOfConstants) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("#define PARTS 3\n"
                                         "const int PAGES = 16;\n"
                                         "uniform vec4 u_pages[PAGES * PARTS];\n"
                                         "uniform vec4 u_plain[PAGES];\n"
                                         "uniform float u_after = 2.0;"),
                                error);
    if (!made)
        FAIL() << error;
    ASSERT_NE(made->uniform("u_pages"), nullptr);
    EXPECT_EQ(made->uniform("u_pages")->count, 48u);
    EXPECT_EQ(made->uniform("u_plain")->count, 16u);
    EXPECT_FLOAT_EQ(value<float>(*made, "u_after"), 2.0f);
    for (const auto* size : {"", "PAGES *", "PAGES + 1", "UNKNOWN", "PAGES * 0"}) {
        const auto source =
            "const int PAGES = 16;\nuniform vec4 u_pages[" + std::string(size) + "];";
        EXPECT_FALSE(to_vulkan(vertex, fragment(source), error)) << size;
    }
}

TEST(VulkanGlslRewrite, LiftsUniformsWithDefaultsIntoOneAlignedBlock) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("uniform vec3 u_tint = vec3(0.04, -0.18, 0.26);\n"
                                         "uniform float u_after = 1e-3;\n"
                                         "uniform float u_shared = 2.0;\n"
                                         "uniform vec4 u_gray = vec4(0.5);\n"
                                         "uniform int u_mode = -3; // uniform int u_no;\n"
                                         "uniform bool u_fast = true;\n"
                                         "uniform vec3 u_samples[64];\n"
                                         "uniform mat4 u_view;"),
                                error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_EQ(program.uniforms.size(), 8u);
    EXPECT_EQ(program.uniform("u_no"), nullptr);
    EXPECT_FLOAT_EQ(value<float>(program, "u_shared"), 2.0f);
    EXPECT_FLOAT_EQ(value<float>(program, "u_tint", 1), -0.18f);
    EXPECT_FLOAT_EQ(value<float>(program, "u_after"), 1e-3f);
    EXPECT_FLOAT_EQ(value<float>(program, "u_gray", 3), 0.5f);
    EXPECT_EQ(value<int>(program, "u_mode"), -3);
    EXPECT_EQ(value<std::uint32_t>(program, "u_fast"), 1u);
    // std140: a vec3 starts on 16 bytes and leaves room for one scalar.
    EXPECT_EQ(program.uniform("u_tint")->offset, 16u);
    EXPECT_EQ(program.uniform("u_after")->offset, 28u);
    EXPECT_EQ(program.uniform("u_samples")->offset % 16, 0u);
    EXPECT_EQ(program.uniform("u_view")->offset - program.uniform("u_samples")->offset, 64u * 16u);
    EXPECT_EQ(program.defaults.size() % 16, 0u);

    // Each stage declares only what it had. Both agree on where it lives.
    const std::string shared = "layout(offset = 0) float u_shared;";
    EXPECT_NE(program.vertex.find(shared), std::string::npos) << program.vertex;
    EXPECT_NE(program.fragment.find(shared), std::string::npos) << program.fragment;
    EXPECT_EQ(program.vertex.find("u_tint"), std::string::npos);
    EXPECT_EQ(program.fragment.find("uniform float"), std::string::npos);
}

TEST(VulkanGlslRewrite, SplitsSharedDeclarationsAndFillsMatrixDiagonals) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("uniform mat4 u_first, u_second, u_third;\n"
                                         "uniform mat4 u_clip = mat4(2.0);\n"
                                         "#define MOONLIGHT vec3(0.5, 0.75, 1.0)\n"
                                         "uniform vec3 u_moon = MOONLIGHT;\n"
                                         "layout(location = 1) out float Reactive;"),
                                error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_EQ(program.uniform("u_second")->offset, program.uniform("u_first")->offset + 64u);
    EXPECT_EQ(program.uniform("u_third")->offset, program.uniform("u_first")->offset + 128u);
    for (std::size_t i = 0; i < 16; ++i)
        EXPECT_FLOAT_EQ(value<float>(program, "u_clip", i), i % 5 ? 0.0f : 2.0f) << i;
    EXPECT_FLOAT_EQ(value<float>(program, "u_moon", 1), 0.75f); // A macro may be the default.
    // The only unnumbered output takes the free first place.
    EXPECT_NE(program.fragment.find("layout(location = 0) out vec4 FragColor;"), std::string::npos)
        << program.fragment;
}

TEST(VulkanGlslRewrite, NumbersSamplersVaryingsAndTheLoneOutput) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("uniform sampler2D u_scene;\n"
                                         "layout(binding = 7) uniform sampler3D u_volume;\n"
                                         "flat in int Layer;"),
                                error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    ASSERT_NE(program.sampler("u_volume"), nullptr);
    EXPECT_EQ(program.sampler("u_scene")->binding, 1u);
    EXPECT_EQ(program.sampler("u_volume")->binding, 2u);
    EXPECT_EQ(program.sampler("u_volume")->dimension, Rhi::ViewDimension::Volume3D);
    for (const char* text : {"layout(binding = 1) uniform sampler2D u_scene;",
                             "layout(binding = 2) uniform sampler3D u_volume;",
                             "layout(location = 0) in vec2 TexCoords;",
                             "layout(location = 1) flat in int Layer;",
                             "layout(location = 0) out vec4 FragColor;"})
        EXPECT_NE(program.fragment.find(text), std::string::npos) << text << program.fragment;
    EXPECT_NE(program.vertex.find("layout(location = 0) out vec2 TexCoords;"), std::string::npos);
    EXPECT_NE(program.vertex.find("layout(location = 1) flat out int Layer;"), std::string::npos);
}

TEST(VulkanGlslRewrite, FlipsOnlyTheVertexStage) {
    std::string error;
    const auto made = to_vulkan(vertex, fragment(""), error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_NE(program.vertex.find("gl_Position.y = -gl_Position.y;"), std::string::npos);
    EXPECT_NE(program.vertex.find("void lumin_stage_main() {"), std::string::npos);
    EXPECT_EQ(program.fragment.find("gl_Position"), std::string::npos);
}

TEST(VulkanGlslRewrite, KeepsPointsOnePixelWide) {
    const auto listed = [](const std::string& outputs) {
        return "#version 450 core\nlayout(location = 0) in vec3 aPos;\nout gl_PerVertex {" +
               outputs +
               "};\nout vec2 TexCoords;\nvoid main() {\n    TexCoords = aPos.xy;\n"
               "    gl_Position = vec4(aPos, 1.0);\n}\n";
    };
    const auto count = [](const std::string& text, std::string_view word) {
        std::size_t found = 0;
        for (auto at = text.find(word); at != std::string::npos; at = text.find(word, at + 1))
            ++found;
        return found;
    };
    std::string error;
    for (const std::string& source : {std::string(vertex),
                                      listed(" vec4 gl_Position; "),
                                      listed(" vec4 gl_Position; float gl_PointSize; ")}) {
        const auto made = to_vulkan(source, fragment(""), error);
        if (!made)
            FAIL() << error;
        const VulkanProgram& program = *made;
        EXPECT_EQ(count(program.vertex, "gl_PointSize = 1.0;"), 1u) << program.vertex;
        EXPECT_EQ(count(program.vertex, "float gl_PointSize;"), source == vertex ? 0u : 1u)
            << program.vertex;
    }
}

TEST(VulkanGlslRewrite, CarriesTheClipDistanceToTheFragmentStage) {
    const auto clipped = [](const std::string& size, const std::string& use) {
        return "#version 450 core\nlayout(location = 0) in vec3 aPos;\nout gl_PerVertex {\n"
               "    vec4 gl_Position;\n    float gl_ClipDistance[" +
               size + "];\n};\nout vec2 TexCoords;\nvoid main() {\n    TexCoords = aPos.xy;\n" +
               "    " + use + " = aPos.z;\n    gl_Position = vec4(aPos, 1.0);\n}\n";
    };
    std::string error;
    const auto made =
        to_vulkan(clipped("1", "gl_ClipDistance[0]"), fragment("uniform float u_x;"), error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_EQ(program.vertex.find("gl_ClipDistance"), std::string::npos) << program.vertex;
    for (const std::string text :
         {"layout(location = 1) out float lumin_clip_distance;", "lumin_clip_distance = aPos.z;"})
        EXPECT_NE(program.vertex.find(text), std::string::npos) << text << program.vertex;
    for (const std::string text : {"layout(location = 1) in float lumin_clip_distance;",
                                   "void lumin_stage_main() {",
                                   "if (lumin_clip_distance < 0.0)\n        discard;"})
        EXPECT_NE(program.fragment.find(text), std::string::npos) << text << program.fragment;

    EXPECT_FALSE(to_vulkan(clipped("2", "gl_ClipDistance[1]"), fragment(""), error));
    EXPECT_FALSE(to_vulkan(clipped("1", "gl_ClipDistance[i]"), fragment(""), error));
}

TEST(VulkanGlslRewrite, CountsTheLocationsOfAStructure) {
    const auto passing = [](const std::string& member) {
        const std::string record =
            "struct Record {\n    vec3 origin; int flag;\n    vec2 spans[4];\n    " + member +
            ";\n};\n";
        return std::pair{"#version 450 core\nlayout(location = 0) in vec3 aPos;\n" + record +
                             "flat out Record record;\nout vec2 TexCoords;\nvoid main() {\n"
                             "    record.origin = aPos;\n    TexCoords = aPos.xy;\n"
                             "    gl_Position = vec4(aPos, 1.0);\n}\n",
                         fragment(record + "flat in Record record;")};
    };
    std::string error;
    const auto [vertex_stage, fragment_stage] = passing("mat3 turn");
    const auto made = to_vulkan(vertex_stage, fragment_stage, error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_NE(program.vertex.find("layout(location = 0) flat out Record record;"),
              std::string::npos)
        << program.vertex;
    // Two members, four spans and three columns come first.
    EXPECT_NE(program.vertex.find("layout(location = 9) out vec2 TexCoords;"), std::string::npos)
        << program.vertex;
    EXPECT_NE(program.fragment.find("layout(location = 9) in vec2 TexCoords;"), std::string::npos)
        << program.fragment;

    const auto [wide_vertex, wide_fragment] = passing("double wide");
    EXPECT_FALSE(to_vulkan(wide_vertex, wide_fragment, error));
    EXPECT_NE(error.find("Record"), std::string::npos) << error;
}

TEST(VulkanGlslRewrite, RefusesWhatItCannotCarryOverExactly) {
    EXPECT_NE(refusal("uniform mat2 u_turn;").find("mat2"), std::string::npos);
    refusal("uniform float a, b = 2.0;");
    refusal("uniform float a[2], b;");
    refusal("uniform sampler2D a, b;");
    refusal("uniform mat3 u_turn = mat3(1.0);"); // Its columns are padded.
    refusal("uniform sampler2D u_maps[4];");
    refusal("uniform sampler2DShadow u_shadow;");
    refusal("const float x = 1.0;\nuniform float u_value = x;");
    refusal("uniform float u_shared = 3.0;"); // The vertex stage says 2.0.
    refusal("uniform int u_shared;");
    refusal("layout(location = 3) uniform float u_value;");
    refusal("layout(std140) uniform Block { vec4 value; };");
    refusal("layout(std430) buffer Block { vec4 value[]; };");
    refusal("layout(binding = 2) buffer Block { vec4 value[]; };");
    refusal("struct Inner { float x[2]; };\nuniform Inner u_inner;");
    refusal("uniform float u_many[COUNT];");
    refusal("#if FEATURE > 1\nuniform float u_value;\n#endif");
    // Only the driver knows which extensions it has.
    refusal("#ifdef GL_ARB_bindless_texture\nuniform float u_value;\n#endif");
    refusal("#include \"other.glsl\"");
    refusal("in vec3 Missing;");
    refusal("in vec4 TexCoord;");
    refusal("out vec4 Second;"); // Two outputs, neither numbered.
    refusal("layout(location = 0) out vec4 First;");
    std::string error;
    EXPECT_FALSE(
        to_vulkan("#version 450 core\nin vec3 aPos;\nvoid main() {}", fragment(""), error));
    EXPECT_FALSE(to_vulkan("#version 450 core\n", fragment(""), error));
}

TEST(VulkanGlslRewrite, ResolvesConditionsTheSourceDecidesItself) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("#define COUNT 3\n#define ON\n"
                                         "#ifdef ON\nuniform float u_on[COUNT];\n"
                                         "#else\nuniform float u_off;\n#endif\n"
                                         "#ifndef ON\n#undef COUNT\nuniform int u_never;\n"
                                         "#endif\nuniform ivec2 u_last;"),
                                error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_EQ(program.uniform("u_off"), nullptr);
    EXPECT_EQ(program.uniform("u_never"), nullptr);
    ASSERT_NE(program.uniform("u_on"), nullptr);
    EXPECT_EQ(program.uniform("u_on")->count, 3u);
    EXPECT_NE(program.uniform("u_last"), nullptr);
    EXPECT_EQ(program.fragment.find("#ifdef"), std::string::npos) << program.fragment;
}

// The identity capture wraps the main function of a shader that knows no identities.
TEST(VulkanGlslRewrite, KeepsTheWrappedMainApartFromTheWrapper) {
    std::string error;
    const auto program = to_vulkan("#version 450 core\nvoid main() { gl_Position = vec4(0); }\n",
                                   R"(#version 450 core
#define main original_main
layout(location = 0) out vec4 color;
// main draws the picture.
void main() { color = vec4(1); }
#undef main
layout(location = 6) out uvec4 zero;
void main() { original_main(); zero = uvec4(0); }
)",
                                   error);
    if (!program)
        FAIL() << error;
    const auto& text = program->fragment;
    EXPECT_EQ(text.find("#define main"), std::string::npos) << text;
    EXPECT_NE(text.find("void original_main() { color = vec4(1); }"), std::string::npos) << text;
    EXPECT_NE(text.find("void main() { original_main(); zero = uvec4(0); }"), std::string::npos)
        << text;
}

TEST(VulkanGlslRewrite, LaysOutStructuresAndMatricesAsStd140) {
    std::string error;
    const auto made = to_vulkan(vertex,
                                fragment("struct Light { vec3 position; float radius; "
                                         "vec3 color; };\n"
                                         "uniform mat3 u_turn;\n"
                                         "uniform Light u_sun;\n"
                                         "uniform Light u_lights[2];"),
                                error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    // u_shared takes the first four bytes.
    EXPECT_EQ(program.uniform("u_turn")->offset, 16u);
    EXPECT_EQ(program.uniform("u_sun.position")->offset, 64u);
    EXPECT_EQ(program.uniform("u_sun.radius")->offset, 76u);
    EXPECT_EQ(program.uniform("u_sun.color")->offset, 80u);
    EXPECT_EQ(program.uniform("u_lights[0].position")->offset, 96u);
    EXPECT_EQ(program.uniform("u_lights[1].color")->offset, 144u);
    EXPECT_EQ(program.defaults.size(), 160u);
    // The block uses the structure, so the structure has to come first.
    const auto structure = program.fragment.find("struct Light");
    ASSERT_NE(structure, std::string::npos);
    EXPECT_LT(structure, program.fragment.find(VulkanProgram::block_name));
    EXPECT_EQ(program.fragment.find("struct Light", structure + 1), std::string::npos);
}

TEST(VulkanGlslRewrite, FindsOneElementOfAnArray) {
    std::string error;
    const auto made = to_vulkan(vertex, fragment("uniform vec3 u_points[4];"), error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    const auto start = program.uniform("u_points")->offset;
    const auto third = program.locate("u_points[2]");
    if (!third)
        FAIL() << "the third point is missing";
    EXPECT_EQ(third->offset, start + 32u);
    EXPECT_EQ(third->count, 2u);
    for (const char* name : {"u_points[4]", "u_points[x]", "u_points[]", "u_other[0]"})
        EXPECT_FALSE(program.locate(name)) << name;
}

TEST(VulkanGlslRewrite, GivesBlocksAndMatricesTheirOwnNumbers) {
    std::string error;
    const auto made = to_vulkan(
        "#version 450 core\nlayout(location = 0) in mat4 aModel;\n"
        "layout(std430, binding = 5) readonly buffer Rows { vec4 rows[]; };\n"
        "out VS_OUT {\n    flat int id;\n    mat3 basis;\n} vs_out;\nout vec2 TexCoords;\n"
        "void main() { gl_Position = aModel[0] + rows[gl_InstanceID]; }\n",
        fragment("uniform sampler2D u_scene;\n"
                 "layout(std140, binding = 5) uniform Frame { vec4 value; };\n"
                 "in VS_OUT { flat int id; mat3 basis; } fs_in;"),
        error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    ASSERT_EQ(program.buffers.size(), 2u);
    EXPECT_EQ(program.buffers[0].name, "Rows");
    EXPECT_TRUE(program.buffers[0].read_only);
    EXPECT_FALSE(program.buffers[0].uniform);
    EXPECT_TRUE(program.buffers[1].uniform);
    EXPECT_EQ(program.buffers[0].gl_binding, program.buffers[1].gl_binding);
    EXPECT_EQ(program.buffers[0].binding, 2u); // After the block and the sampler.
    EXPECT_EQ(program.buffers[1].binding, 3u);
    EXPECT_NE(program.vertex.find("layout(std430, binding = 2) readonly buffer Rows"),
              std::string::npos)
        << program.vertex;
    // One integer and three matrix columns fill locations 0 to 3.
    EXPECT_NE(program.vertex.find("layout(location = 4) out vec2 TexCoords"), std::string::npos)
        << program.vertex;
    EXPECT_NE(program.fragment.find("layout(location = 0) in VS_OUT"), std::string::npos)
        << program.fragment;
    EXPECT_TRUE(program.counts_instances);
    EXPECT_NE(program.vertex.find("rows[gl_InstanceIndex]"), std::string::npos);
}

// Some Vulkan compilers take unpackHalf2x16(packHalf2x16(x)) for x, which loses the rounding.
TEST(VulkanGlslRewrite, SpellsOutHowHalvesAreUnpacked) {
    std::string error;
    const auto made_plain = to_vulkan(vertex, fragment(""), error);
    if (!made_plain)
        FAIL() << error;
    const VulkanProgram& plain = *made_plain;
    EXPECT_EQ(plain.fragment.find("lumin_unpack_half"), std::string::npos);
    const auto made = to_vulkan(
        vertex,
        fragment("float rounded(float x) { return unpackHalf2x16(packHalf2x16(vec2(x))).x; }\n"),
        error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    const auto& text = program.fragment;
    EXPECT_EQ(text.find("unpackHalf2x16"), std::string::npos) << text;
    const auto helper = text.find("vec2 lumin_unpack_half(uint pair)");
    const auto use = text.find("return lumin_unpack_half(packHalf2x16(vec2(x))).x;");
    ASSERT_NE(helper, std::string::npos) << text;
    ASSERT_NE(use, std::string::npos) << text;
    EXPECT_LT(helper, use);
}

TEST(VulkanGlslRewrite, CountsTheLocationsOfEveryVertexInput) {
    std::string error;
    const auto made =
        to_vulkan("#version 450 core\nlayout(location = 0) in vec3 aPos;\n"
                  "layout(location = 3) in mat4 aModel;\nlayout(location = 7) in uvec4 aBones;\n"
                  "out vec2 TexCoords;\nvoid main() { TexCoords = aPos.xy;\n"
                  "gl_Position = aModel * vec4(aPos + vec3(aBones.xyz), 1.0); }\n",
                  fragment("uniform sampler2D u_scene;"),
                  error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    ASSERT_EQ(program.inputs.size(), 3u);
    for (const auto& input : program.inputs)
        EXPECT_EQ(input.slots, input.name == "aModel" ? 4u : 1u) << input.name;
}

TEST(VulkanGlslRewrite, RewritesComputeInterfaces) {
    std::string error;
    const auto made =
        to_vulkan_compute("#version 450 core\nlayout(local_size_x = 8) in;\n"
                          "uniform sampler2D u_src;\nuniform ivec2 u_size;\n"
                          "layout(r32f, binding = 0) uniform writeonly image2D u_dst;\n"
                          "layout(std430, binding = 0) buffer Sums { uint sums[]; };\n"
                          "void main() { imageStore(u_dst, ivec2(0), vec4(0)); }\n",
                          error);
    if (!made)
        FAIL() << error;
    const VulkanProgram& program = *made;
    EXPECT_TRUE(program.vertex.empty());
    ASSERT_EQ(program.images.size(), 1u);
    ASSERT_EQ(program.buffers.size(), 1u);
    EXPECT_EQ(program.buffers[0].binding, 2u);
    EXPECT_EQ(program.images[0].binding, 3u);
    for (const char* text : {"layout(local_size_x = 8) in;",
                             "layout(r32f, binding = 3) uniform writeonly image2D u_dst;",
                             "layout(std430, binding = 2) buffer Sums"})
        EXPECT_NE(program.compute.find(text), std::string::npos) << text << program.compute;
    EXPECT_FALSE(to_vulkan_compute("#version 450 core\nuniform image2D u_dst;\n"
                                   "void main() {}\n",
                                   error));
}

std::string shader(const std::string& name) {
    std::ifstream file(std::string(LUMINUMBRA_SOURCE_ROOT "/res/shaders/") + name);
    EXPECT_TRUE(file) << name;
    std::string text;
    for (std::string line; std::getline(file, line);) {
        constexpr std::string_view include = "#include \"";
        text += line.starts_with(include)
                    ? shader(line.substr(include.size(),
                                         line.find('"', include.size()) - include.size()))
                    : line + "\n";
    }
    return text;
}

// The shipped shaders, so an edit that Vulkan cannot take fails here and not on
// a player's machine. A program that starts to work must move to the first list.
TEST(VulkanGlslRewrite, AcceptsTheShippedPrograms) {
    constexpr std::pair<const char*, const char*> programs[] = {
        {"ssao.vert", "ssao.frag"},
        {"ssao.vert", "ssao_gtao.frag"},
        {"ssao.vert", "ssao_blur.frag"},
        {"ssao.vert", "ssao_bilateral_upsample.frag"},
        {"ssao.vert", "god_rays.frag"},
        {"ssao.vert", "volumetric_lighting.frag"},
        {"ssao.vert", "cloud_composite.frag"},
        {"ssao.vert", "weather_system.frag"},
        {"ssao.vert", "taau_resolve.frag"},
        {"ssao.vert", "post.frag"},
        {"fullscreen_tri.vert", "debug_view.frag"},
        {"fullscreen_tri.vert", "scent_decal.frag"},
        {"skybox.vert", "skybox.frag"},
        {"lighting_pass.vert", "lighting_pass.frag"},
        {"lightning_overlay.vert", "lightning_overlay.frag"},
        {"decal_box.vert", "decal_box.frag"},
        {"g_buffer.vert", "g_buffer.frag"},
        {"instanced_mesh.vert", "g_buffer.frag"},
        {"skinned_mesh.vert", "g_buffer.frag"},
        {"static_asset.vert", "static_asset.frag"},
        {"tree_impostor.vert", "tree_impostor.frag"},
        {"foliage.vert", "foliage.frag"},
        {"plant_procgen.vert", "plant_procgen.frag"},
        {"shadow_map.vert", "shadow_map.frag"},
        {"shadow_tint.vert", "shadow_tint.frag"},
        {"water.vert", "water.frag"},
        {"water_motion.vert", "water_motion.frag"},
        {"glass_oit.vert", "glass_oit.frag"},
        {"rml.vert", "rml.frag"},
    };
    std::string error;
    for (const auto& [first, second] : programs)
        EXPECT_TRUE(to_vulkan(shader(first), shader(second), error))
            << first << " + " << second << ": " << error;
    for (const char* name : {"luminance_reduce.comp",
                             "hiz_pyramid.comp",
                             "cloud_shadow.comp",
                             "froxel_inject.comp",
                             "froxel_integrate.comp",
                             "instance_cull.comp",
                             "grass_scatter.comp",
                             "grass_compact_prefix.comp",
                             "plant_grow.comp",
                             "plant_scale.comp"})
        EXPECT_TRUE(to_vulkan_compute(shader(name), error)) << name << ": " << error;
}

AdapterFacts capable(AdapterKind kind) {
    AdapterFacts facts;
    facts.kind = kind;
    facts.graphics_queue = facts.compute = facts.independent_blend = true;
    facts.max_texture_2d = required_texture_2d;
    facts.max_texture_3d = required_texture_3d;
    return facts;
}

TEST(VulkanDeviceProbe, NamesEveryMissingRequirement) {
    EXPECT_TRUE(missing_requirements(capable(AdapterKind::Discrete)).empty());
    EXPECT_EQ(missing_requirements({}).size(), 5u);
    auto facts = capable(AdapterKind::Discrete);
    facts.max_texture_2d = 8192;
    const auto refusals = missing_requirements(facts);
    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].feature, "2D texture size");
    EXPECT_NE(refusals[0].reason.find("8192"), std::string::npos);
}

TEST(VulkanDeviceProbe, OptionalFeaturesNeverRefuseTheDevice) {
    const auto facts = capable(AdapterKind::Integrated);
    EXPECT_EQ(missing_options(facts).size(), 3u);
    EXPECT_TRUE(missing_requirements(facts).empty());
}

TEST(VulkanDeviceProbe, PrefersUsableHardwareOverSoftware) {
    EXPECT_FALSE(choose_adapter({}));
    std::array adapters{capable(AdapterKind::Software),
                        capable(AdapterKind::Integrated),
                        capable(AdapterKind::Discrete),
                        capable(AdapterKind::Discrete)};
    EXPECT_EQ(choose_adapter(adapters), 2u);
    adapters[2].compute = adapters[3].compute = false;
    EXPECT_EQ(choose_adapter(adapters), 1u);
    adapters[1].compute = false;
    EXPECT_EQ(choose_adapter(adapters), 0u);
    adapters[0].compute = false;
    EXPECT_FALSE(choose_adapter(adapters));
}

TEST(VulkanDeviceProbe, CallsHardwareUntestedUntilARunIsRecorded) {
    auto adapter = capable(AdapterKind::Discrete);
    for (const auto& row : vendor_runs()) {
        adapter.vendor_id = row.vendor_id;
        EXPECT_EQ(hardware_status(adapter),
                  row.run.empty() ? "untested" : "recorded run: " + std::string(row.run));
    }
    // Nobody can run these two yet, so a filled row would be a false claim.
    for (const std::uint32_t vendor : {0x1002u, 0x8086u}) {
        adapter.vendor_id = vendor;
        EXPECT_EQ(hardware_status(adapter), "untested") << vendor_name(vendor);
    }
    adapter.vendor_id = 0x1234;
    EXPECT_EQ(hardware_status(adapter), "untested");
    EXPECT_EQ(vendor_name(0x1234), "vendor 0x1234");

    constexpr VendorRun runs[] = {{0x1234, "Example", "2026-12-23, driver 1"}};
    EXPECT_EQ(hardware_status(adapter, runs), "recorded run: 2026-12-23, driver 1");
    // A software driver may carry any vendor id and still proves nothing.
    adapter.kind = AdapterKind::Software;
    EXPECT_EQ(hardware_status(adapter, runs), "software driver");
}

TEST(VulkanDeviceProbe, ReportSaysWhatIsLiveAndNeverClaimsAnUntestedVendorPassed) {
    CapabilitySnapshot snapshot;
    snapshot.failure = DeviceFailure::NoDriver;
    EXPECT_NE(capability_report(snapshot).find("effective: none"), std::string::npos);

    snapshot.failure = DeviceFailure::None;
    snapshot.effective = Luminumbra::Rendering::Rhi::Backend::Vulkan;
    snapshot.adapter = capable(AdapterKind::Discrete);
    snapshot.adapter.name = "Radeon";
    snapshot.adapter.vendor_id = 0x1002;
    snapshot.adapter.driver = "Example driver 24.1";
    snapshot.adapter.driver_version = 0x18;
    snapshot.adapter.feature_bits = 0x1000000000000005u;
    snapshot.adapter.local_memory_bytes = 3u << 20;
    snapshot.refusals = {{"validation", "layer missing"}};
    const auto report = capability_report(snapshot);
    for (const char* line : {"effective: vulkan",
                             "vendor: AMD (0x1002)",
                             "hardware status: untested",
                             "driver: Example driver 24.1",
                             "driver version: 0x0018",
                             "feature bits: 0x1000000000000005",
                             "local memory: 3 MiB",
                             "validation layer: not loaded",
                             "refused validation: layer missing"})
        EXPECT_NE(report.find(line), std::string::npos) << line << " in\n" << report;
    for (const char* claim : {"passed", "qualified"})
        EXPECT_EQ(report.find(claim), std::string::npos) << report;
}

TEST(VulkanDeviceProbe, MemoryReportGivesThePeakAndTheBudget) {
    EXPECT_EQ(memory_report({.used_bytes = 5u << 20, .budget_bytes = 9u << 20}),
              "peak memory: 5 MiB\nmemory budget: 9 MiB");
}
} // namespace
