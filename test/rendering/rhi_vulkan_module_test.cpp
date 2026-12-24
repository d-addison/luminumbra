#include "rendering/rhi/diligent/BuiltinShaders.h"
#include "rendering/rhi/diligent/GlslShader.h"
#include "rendering/rhi/diligent/ShaderModules.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace Luminumbra::Rendering::Rhi::DiligentBackend;

namespace {
constexpr const char* changed_text = "#version 450\nvoid main() { gl_Position = vec4(1.0); }\n";

ShaderModules two_modules() {
    ShaderModules modules;
    EXPECT_TRUE(modules.add(ShaderModules::key(ModuleStage::Vertex, "a"),
                            {ModuleStage::Vertex, "first", {0x07230203, 1, 2}}));
    EXPECT_TRUE(modules.add(ShaderModules::key(ModuleStage::Compute, "b"),
                            {ModuleStage::Compute, "second", {0x07230203, 3}}));
    return modules;
}
} // namespace

TEST(RhiVulkanModules, ComeBackFromTheirFile) {
    const auto modules = two_modules();
    const auto bytes = modules.encode();
    EXPECT_EQ(bytes, two_modules().encode());
    std::string error;
    const auto read = ShaderModules::decode(bytes, error);
    ASSERT_TRUE(read) << error;
    ASSERT_EQ(read->all().size(), 2u);
    const auto* first = read->find(ModuleStage::Vertex, "a");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->program, "first");
    EXPECT_EQ(first->words, (std::vector<std::uint32_t>{0x07230203, 1, 2}));
}

TEST(RhiVulkanModules, NeverStandInForAnotherText) {
    auto modules = two_modules();
    EXPECT_EQ(modules.find(ModuleStage::Vertex, "a "), nullptr);
    EXPECT_EQ(modules.find(ModuleStage::Fragment, "a"), nullptr);
    EXPECT_FALSE(modules.add(ShaderModules::key(ModuleStage::Vertex, "a"),
                             {ModuleStage::Vertex, "other", {0x07230203}}));
    EXPECT_EQ(modules.find(ModuleStage::Vertex, "a")->program, "first");
}

TEST(RhiVulkanModules, RefuseADamagedFile) {
    const auto bytes = two_modules().encode();
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        std::string error;
        EXPECT_FALSE(ShaderModules::decode(std::string_view(bytes).substr(0, length), error));
        EXPECT_FALSE(error.empty()) << length;
    }
    for (std::size_t at = 0; at < bytes.size(); ++at) {
        auto damaged = bytes;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x10);
        std::string error;
        EXPECT_FALSE(ShaderModules::decode(damaged, error)) << at;
    }
    std::string error;
    EXPECT_FALSE(ShaderModules::decode(bytes + "x", error));
    EXPECT_FALSE(ShaderModules::load("no/such/vulkan.modules", error));
    EXPECT_FALSE(error.empty());
}

TEST(RhiVulkanModules, SupplyTheShadersOfTheGame) {
    auto made = VulkanTest::validated();
    ASSERT_TRUE(made.device) << VulkanTest::joined(made.snapshot);
    auto& shaders = made.device->shaders();
    ASSERT_FALSE(shaders.modules.all().empty());
    std::string error;
    EXPECT_TRUE(compile_glsl(
        *made.device, Diligent::SHADER_TYPE_VERTEX, "window", std::string(window_vertex), error))
        << error;
    EXPECT_EQ(shaders.from_modules, 1u);
    EXPECT_EQ(shaders.compiled_here, 0u);

    EXPECT_TRUE(
        compile_glsl(*made.device, Diligent::SHADER_TYPE_VERTEX, "changed", changed_text, error))
        << error;
    EXPECT_EQ(shaders.from_modules, 1u);
    EXPECT_EQ(shaders.compiled_here, 1u);
    VulkanTest::expect_clean(made.device);
}

TEST(RhiVulkanModules, AreRequiredInAPackagedGame) {
    auto made = VulkanTest::validated();
    ASSERT_TRUE(made.device) << VulkanTest::joined(made.snapshot);
    auto& shaders = made.device->shaders();
    shaders.policy = ModulePolicy::Require;
    std::string error;
    EXPECT_FALSE(
        compile_glsl(*made.device, Diligent::SHADER_TYPE_VERTEX, "changed", changed_text, error));
    EXPECT_NE(error.find("changed has no compiled module"), std::string::npos) << error;
    EXPECT_EQ(shaders.compiled_here, 0u);
    VulkanTest::expect_clean(made.device);
}
