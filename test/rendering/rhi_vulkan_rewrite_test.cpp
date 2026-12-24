#include "rendering/rhi/diligent/DeviceProbe.h"
#include "rendering/rhi/diligent/VulkanGlsl.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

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

TEST(VulkanGlslRewrite, LiftsUniformsWithDefaultsIntoOneAlignedBlock) {
    std::string error;
    const auto program = to_vulkan(vertex,
                                   fragment("uniform vec3 u_tint = vec3(0.04, -0.18, 0.26);\n"
                                            "uniform float u_after = 1e-3;\n"
                                            "uniform float u_shared = 2.0;\n"
                                            "uniform vec4 u_gray = vec4(0.5);\n"
                                            "uniform int u_mode = -3; // uniform int u_no;\n"
                                            "uniform bool u_fast = true;\n"
                                            "uniform vec3 u_samples[64];\n"
                                            "uniform mat4 u_view;"),
                                   error);
    ASSERT_TRUE(program) << error;
    EXPECT_EQ(program->uniforms.size(), 8u);
    EXPECT_EQ(program->uniform("u_no"), nullptr);
    EXPECT_FLOAT_EQ(value<float>(*program, "u_shared"), 2.0f);
    EXPECT_FLOAT_EQ(value<float>(*program, "u_tint", 1), -0.18f);
    EXPECT_FLOAT_EQ(value<float>(*program, "u_after"), 1e-3f);
    EXPECT_FLOAT_EQ(value<float>(*program, "u_gray", 3), 0.5f);
    EXPECT_EQ(value<int>(*program, "u_mode"), -3);
    EXPECT_EQ(value<std::uint32_t>(*program, "u_fast"), 1u);
    // std140: a vec3 starts on 16 bytes and leaves room for one scalar.
    EXPECT_EQ(program->uniform("u_tint")->offset, 16u);
    EXPECT_EQ(program->uniform("u_after")->offset, 28u);
    EXPECT_EQ(program->uniform("u_samples")->offset % 16, 0u);
    EXPECT_EQ(program->uniform("u_view")->offset - program->uniform("u_samples")->offset,
              64u * 16u);
    EXPECT_EQ(program->defaults.size() % 16, 0u);

    // Each stage declares only what it had. Both agree on where it lives.
    const std::string shared = "layout(offset = 0) float u_shared;";
    EXPECT_NE(program->vertex.find(shared), std::string::npos) << program->vertex;
    EXPECT_NE(program->fragment.find(shared), std::string::npos) << program->fragment;
    EXPECT_EQ(program->vertex.find("u_tint"), std::string::npos);
    EXPECT_EQ(program->fragment.find("uniform float"), std::string::npos);
}

TEST(VulkanGlslRewrite, NumbersSamplersVaryingsAndTheLoneOutput) {
    std::string error;
    const auto program = to_vulkan(vertex,
                                   fragment("uniform sampler2D u_scene;\n"
                                            "layout(binding = 7) uniform sampler3D u_volume;\n"
                                            "flat in int Layer;"),
                                   error);
    ASSERT_TRUE(program) << error;
    ASSERT_NE(program->sampler("u_volume"), nullptr);
    EXPECT_EQ(program->sampler("u_scene")->binding, 1u);
    EXPECT_EQ(program->sampler("u_volume")->binding, 2u);
    EXPECT_EQ(program->sampler("u_volume")->dimension, Rhi::ViewDimension::Volume3D);
    for (const char* text : {"layout(binding = 1) uniform sampler2D u_scene;",
                             "layout(binding = 2) uniform sampler3D u_volume;",
                             "layout(location = 0) in vec2 TexCoords;",
                             "layout(location = 1) flat in int Layer;",
                             "layout(location = 0) out vec4 FragColor;"})
        EXPECT_NE(program->fragment.find(text), std::string::npos) << text << program->fragment;
    EXPECT_NE(program->vertex.find("layout(location = 0) out vec2 TexCoords;"), std::string::npos);
    EXPECT_NE(program->vertex.find("layout(location = 1) flat out int Layer;"), std::string::npos);
}

TEST(VulkanGlslRewrite, FlipsOnlyTheVertexStage) {
    std::string error;
    const auto program = to_vulkan(vertex, fragment(""), error);
    ASSERT_TRUE(program) << error;
    EXPECT_NE(program->vertex.find("gl_Position.y = -gl_Position.y;"), std::string::npos);
    EXPECT_NE(program->vertex.find("void lumin_stage_main() {"), std::string::npos);
    EXPECT_EQ(program->fragment.find("gl_Position"), std::string::npos);
}

TEST(VulkanGlslRewrite, RefusesWhatItCannotCarryOverExactly) {
    EXPECT_NE(refusal("uniform mat3 u_normal;").find("mat3"), std::string::npos);
    refusal("uniform float a, b;");
    refusal("uniform sampler2D u_maps[4];");
    refusal("uniform sampler2DShadow u_shadow;");
    refusal("const float x = 1.0;\nuniform float u_value = x;");
    refusal("uniform float u_shared = 3.0;"); // The vertex stage says 2.0.
    refusal("uniform int u_shared;");
    refusal("layout(location = 3) uniform float u_value;");
    refusal("layout(std140, binding = 2) uniform Block { vec4 value; };");
    refusal("layout(std430, binding = 2) buffer Block { vec4 value[]; };");
    refusal("#ifdef FEATURE\nuniform float u_value;\n#endif");
    refusal("#include \"other.glsl\"");
    refusal("in vec3 Missing;");
    refusal("in vec4 TexCoord;");
    refusal("out vec4 Second;"); // Two outputs, neither numbered.
    std::string error;
    EXPECT_FALSE(
        to_vulkan("#version 450 core\nin vec3 aPos;\nvoid main() {}", fragment(""), error));
    EXPECT_FALSE(to_vulkan("#version 450 core\n", fragment(""), error));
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
    EXPECT_EQ(missing_options(facts).size(), 2u);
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
    snapshot.refusals = {{"validation", "layer missing"}};
    const auto report = capability_report(snapshot);
    for (const char* line : {"effective: vulkan",
                             "vendor: AMD (0x1002)",
                             "hardware status: untested",
                             "validation layer: not loaded",
                             "refused validation: layer missing"})
        EXPECT_NE(report.find(line), std::string::npos) << line << " in\n" << report;
    for (const char* claim : {"passed", "qualified"})
        EXPECT_EQ(report.find(claim), std::string::npos) << report;
}
} // namespace
