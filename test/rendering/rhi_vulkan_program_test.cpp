#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/rhi/ProgramInspection.h"
#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"
#include "rhi_vulkan_pass_fixture.h"

#include <filesystem>
#include <fstream>
#include <map>

// Shaders that a pass builds while Vulkan is in use. OpenGL never sees them.
namespace VulkanTest {
namespace {
constexpr const char* kVertex = R"(#version 450 core
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 v_uv;
void main() {
    v_uv = uv;
    gl_Position = vec4(position, 1.0);
}
)";
constexpr const char* kFragment = R"(#version 450 core
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 color;
layout(binding = 3) uniform sampler2D u_image;
uniform float u_scale;
void main() { color = vec4(texture(u_image, v_uv).rgb * u_scale, 1.0); }
)";

std::string changed(std::string text, std::string_view from, std::string_view to) {
    const auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

class RhiVulkanProgram : public RhiVulkanPass {
protected:
    void SetUp() override {
        RhiVulkanPass::SetUp();
        const auto* test = testing::UnitTest::GetInstance()->current_test_info();
        folder = std::filesystem::path(testing::TempDir()) /
                 (std::string("lumin_vulkan_program_") + test->name());
        std::filesystem::create_directories(folder);
        write("image.vert", kVertex);
        write("image.frag", kFragment);
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
        RhiVulkanPass::TearDown();
    }

    std::string path(const char* name) const {
        return (folder / name).string();
    }
    void write(const char* name, const std::string& text) const {
        std::ofstream(folder / name, std::ios::trunc) << text;
    }
    std::unique_ptr<Shader> image_shader() const {
        return std::make_unique<Shader>(path("image.vert").c_str(), path("image.frag").c_str());
    }
    static ExpectedLayout image_layout(int unit = 3) {
        ExpectedLayout layout;
        layout.pass_name = "image";
        layout.samplers = {{"u_image", SamplerType::Sampler2D, unit}};
        return layout;
    }

    std::filesystem::path folder;
};

// The benchmark report and the shader panel read what the last frame was drawn with.
TEST_F(RhiVulkanProgram, ReadsAndEditsParametersLikeOpenGl) {
    write("image.frag", R"(#version 450 core
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 color;
struct Sun { vec3 direction; float power; };
uniform float u_gain = 0.5;
uniform vec2 u_delta = vec2(2, 3);
uniform vec3 u_tint = vec3(4, 5, 6);
uniform vec4 u_row = vec4(7, 8, 9, 10);
uniform int u_bias = -1;
uniform bool u_on = false;
uniform mat4 view = mat4(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16);
uniform Sun u_sun;
uniform float u_weights[2] = float[2](1.0, 1.0);
void main() {
    vec4 sum = view * u_row + vec4(u_tint * u_gain, u_bias) + u_delta.xyxy +
               vec4(u_sun.direction, u_sun.power);
    color = u_on ? sum * u_weights[int(v_uv.x * 2.0)] : sum;
}
)");
    using Known = std::map<std::string, Rhi::UniformValue>;
    struct Seen {
        Known first, last;
        std::array<float, 16> view{};
        std::array<float, 3> sun{};
        bool operator==(const Seen&) const = default;
    };
    const auto all = [](Rhi::ProgramHandle program) {
        Known known;
        for (const auto& uniform : Rhi::inspect_uniforms(program))
            known.emplace(uniform.name(), uniform.value());
        return known;
    };
    const auto visit = [&](Seen& seen) {
        const auto shader = image_shader();
        ASSERT_TRUE(shader->IsValid()) << shader->Diagnostic();
        shader->use();
        shader->setVec3("u_sun.direction", {.1f, .2f, .3f});
        const auto program = shader->handle();
        seen.first = all(program);
        const std::map<std::string, Rhi::UniformValue> edits{
            {"u_gain", 1.f},
            {"u_delta", glm::vec2(1, 2)},
            {"u_tint", glm::vec3(11, 22, 33)},
            {"u_row", glm::vec4(40, 50, 60, 2)},
            {"u_bias", 3},
            {"u_on", true},
        };
        for (const auto& uniform : Rhi::inspect_uniforms(program))
            if (const auto edit = edits.find(uniform.name()); edit != edits.end()) {
                EXPECT_TRUE(uniform.edit(edit->second)) << uniform.name();
                EXPECT_FALSE(uniform.edit(glm::vec4(0)) && uniform.value().index() != 3)
                    << uniform.name() << " took another type";
            }
        // The attempt above does change the one that is a vec4.
        for (const auto& uniform : Rhi::inspect_uniforms(program))
            if (uniform.name() == "u_row") {
                EXPECT_TRUE(uniform.edit(edits.at("u_row")));
            }
        seen.last = all(program);
        for (const auto& [name, value] : edits)
            EXPECT_EQ(seen.last.at(name), value) << name;

        EXPECT_TRUE(Rhi::inspect_constant(program, "view", seen.view));
        EXPECT_TRUE(Rhi::inspect_constant(program, "u_sun.direction", seen.sun));
        EXPECT_FALSE(Rhi::inspect_constant(program, "view", seen.sun));
        EXPECT_FALSE(Rhi::inspect_constant(program, "u_sun.direction", seen.view));
        EXPECT_FALSE(Rhi::inspect_constant(program, "u_gain", seen.sun));
        EXPECT_FALSE(Rhi::inspect_constant(program, "missing", seen.sun));

        const auto kept = Rhi::inspect_uniforms(program);
        ASSERT_TRUE(shader->Reload()) << shader->Diagnostic();
        EXPECT_TRUE(Rhi::inspect_uniforms(program).empty());
        EXPECT_FALSE(Rhi::inspect_constant(program, "view", seen.view));
        for (const auto& uniform : kept)
            EXPECT_FALSE(uniform.edit(uniform.value())) << uniform.name();
        EXPECT_EQ(std::get<float>(all(shader->handle()).at("u_gain")), .5f);
    };
    Seen on_gl, on_vulkan;
    ASSERT_NO_FATAL_FAILURE(visit(on_gl));
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_NO_FATAL_FAILURE(visit(on_vulkan));
    }
    EXPECT_EQ(on_gl.first.size(), 8u);
    EXPECT_EQ(on_vulkan, on_gl);
    EXPECT_EQ(on_vulkan.sun, (std::array<float, 3>{.1f, .2f, .3f}));
}

TEST_F(RhiVulkanProgram, DrawsLikeOpenGlAndFollowsReloads) {
    const Rhi::SampledTexture inputs[] = {
        {.name = "u_image", .texture = image("picture", pattern(5)), .binding = 3}};
    const auto target_handle = output("copy");
    const auto draw = [&](const Shader& shader) {
        shader.use();
        shader.setFloat("u_scale", .5f);
        return Rhi::current_device().graphics().draw_fullscreen(
            {.program = shader.handle(),
             .resources = registry,
             .target = target_handle,
             .width = width,
             .height = height,
             .geometry = quad,
             .state = Rhi::ClearColor{.set_viewport = true},
             .binding_exit = Rhi::BindingExit::Unbind,
             .textures = inputs});
    };
    auto& opengl = Rhi::current_device();
    const auto on_gl = image_shader();
    ASSERT_TRUE(on_gl->IsValid());
    ASSERT_TRUE(on_gl->ValidateLayout(image_layout()));

    const Rhi::DeviceScope scope(*draws);
    const auto shader = image_shader();
    ASSERT_TRUE(shader->IsValid()) << shader->Diagnostic();
    EXPECT_EQ(Rhi::Gl::program_name(shader->handle()), 0u) << "OpenGL has the program too";
    ASSERT_TRUE(shader->ValidateLayout(image_layout()));
    const auto compare = [&](const char* what) {
        Pixels expected{};
        {
            const Rhi::DeviceScope gl_scope(opengl);
            ASSERT_TRUE(draw(*on_gl)) << what;
            expected = gl_pixels();
        }
        expect_vertical_detail(expected, what);
        ASSERT_TRUE(draw(*shader)) << what << ": " << draws->last_refusal();
        expect_near(vulkan_pixels(*drawn), expected, 1, what);
    };
    ASSERT_NO_FATAL_FAILURE(compare("first"));

    // A bad edit keeps the program, its layout and its picture.
    const auto before = shader->handle();
    write("image.frag", changed(kFragment, "u_scale, 1.0", "u_missing, 1.0"));
    bad_shaders = 1;
    EXPECT_FALSE(shader->Reload());
    EXPECT_FALSE(shader->Diagnostic().empty());
    write("image.frag", changed(kFragment, "binding = 3", "binding = 4"));
    EXPECT_FALSE(shader->Reload()) << "the pass expects the image in unit 3";
    EXPECT_TRUE(shader->handle() == before);
    ASSERT_NO_FATAL_FAILURE(compare("after bad edits"));

    write("image.frag", changed(kFragment, "u_scale, 1.0", "u_scale * 0.5, 1.0"));
    ASSERT_TRUE(shader->Reload()) << shader->Diagnostic();
    EXPECT_FALSE(shader->handle() == before);
    EXPECT_TRUE(Rhi::declared_layout(shader->handle()));
    {
        const Rhi::DeviceScope gl_scope(opengl);
        ASSERT_TRUE(on_gl->Reload());
    }
    ASSERT_NO_FATAL_FAILURE(compare("after a good edit"));
    EXPECT_FALSE(draws->graphics().draw_fullscreen({.program = before,
                                                    .resources = registry,
                                                    .target = target_handle,
                                                    .width = width,
                                                    .height = height,
                                                    .geometry = quad,
                                                    .state = Rhi::ClearColor{},
                                                    .binding_exit = Rhi::BindingExit::Unbind,
                                                    .textures = inputs}))
        << "the replaced program is still there";
}

// Vulkan has no texture units, but a pass that gets them wrong must not look right on it.
TEST_F(RhiVulkanProgram, RefusesTheUnitsThatOpenGlRefuses) {
    const auto picture = image("picture", pattern(5));
    const auto target_handle = output("copy");
    auto& opengl = Rhi::current_device();
    for (Rhi::Device* device : {&opengl, static_cast<Rhi::Device*>(draws.get())}) {
        SCOPED_TRACE(device == &opengl ? "OpenGL" : "Vulkan");
        const Rhi::DeviceScope scope(*device);
        const auto shader = image_shader();
        ASSERT_TRUE(shader->ValidateLayout(image_layout()));
        shader->use();
        shader->setFloat("u_scale", .5f);
        const auto draws_with = [&](std::span<const Rhi::SampledTexture> inputs) {
            return device->graphics().draw_fullscreen({.program = shader->handle(),
                                                       .resources = registry,
                                                       .target = target_handle,
                                                       .width = width,
                                                       .height = height,
                                                       .geometry = quad,
                                                       .state = Rhi::ClearColor{},
                                                       .binding_exit = Rhi::BindingExit::Unbind,
                                                       .textures = inputs});
        };
        Rhi::SampledTexture input{.name = "u_image", .texture = picture, .binding = 3};
        EXPECT_TRUE(draws_with({&input, 1}));
        input.binding = 4;
        EXPECT_FALSE(draws_with({&input, 1}));
        input.binding = -1; // The place in the list, which is zero.
        EXPECT_FALSE(draws_with({&input, 1}));
        EXPECT_FALSE(draws_with({}));
    }
}

TEST_F(RhiVulkanProgram, RefusesWhatTheDeviceCannotDo) {
    const Rhi::DeviceScope scope(*draws);
    write("image.geom", R"(#version 450 core
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
void main() { EmitVertex(); }
)");
    const auto with_geometry = Shader::WithGeometry(
        path("image.vert").c_str(), path("image.geom").c_str(), path("image.frag").c_str());
    EXPECT_FALSE(with_geometry && with_geometry->IsValid());

    const auto shader = image_shader();
    ASSERT_TRUE(shader->IsValid());
    EXPECT_FALSE(shader->ValidateLayout(image_layout(4)));

    vulkan->finish();
    vulkan->lose("test");
    EXPECT_FALSE(image_shader()->IsValid());
}

// The layouts are what the passes check their shaders against at startup.
TEST_F(RhiVulkanProgram, BuildsEveryShaderThatAPassDeclares) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    const Rhi::DeviceScope scope(*draws);
    ASSERT_FALSE(AllPassShaderLayouts().empty());
    for (const auto& pass : AllPassShaderLayouts()) {
        SCOPED_TRACE(pass.layout_name + " " + std::string(pass.variant()));
        Shader shader((root / pass.vert).string().c_str(), (root / pass.frag).string().c_str());
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        EXPECT_EQ(Rhi::Gl::program_name(shader.handle()), 0u);
        EXPECT_TRUE(shader.ValidateLayout(pass.expected));
        const auto& samplers = shader.Reflected().samplers;
        for (const auto& expected : pass.expected.samplers)
            EXPECT_TRUE(std::ranges::any_of(samplers, [&](const auto& sampler) {
                return sampler.name == expected.name;
            })) << expected.name;
    }
}
} // namespace
} // namespace VulkanTest
