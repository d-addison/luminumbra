#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/ImpostorBake.h"
#include "luminumbra_client/rendering/Mesh.h"

#include <glm/gtc/matrix_transform.hpp>

namespace {
using namespace VulkanTest;
using Luminumbra::u32;
using Luminumbra::u8;
constexpr int grid = 3, tile = 32;

class VulkanAtlas : public VulkanLockstep {
protected:
    void SetUp() override {
        VulkanLockstep::SetUp();
        if (HasFatalFailure() || IsSkipped())
            return;
        // Two texels per layer, so texture directions and the cut-out both matter.
        materials_.albedo = layers(
            {{{200, 60, 20, 255}, {90, 200, 40, 0}, {130, 82, 51, 255}, {60, 40, 200, 255}}});
        materials_.normal = layers({{{128, 128, 255, 255},
                                     {180, 100, 230, 255},
                                     {90, 150, 240, 255},
                                     {128, 128, 255, 255}}});
        materials_.surface =
            layers({{{70, 190, 0, 255}, {250, 30, 0, 255}, {100, 150, 0, 255}, {20, 220, 0, 255}}});
        for (int i = 0; i < grid * grid; ++i) {
            const float turn = static_cast<float>(i) * 0.7f;
            const glm::vec3 eye(
                std::cos(turn) * 4, 1 + 0.3f * static_cast<float>(i), std::sin(turn) * 4);
            views_.push_back(glm::orthoRH_ZO(-1.5f, 1.5f, -1.5f, 1.5f, 8.f, 0.01f) *
                             glm::lookAt(eye, glm::vec3(0), glm::vec3(0, 1, 0)));
        }
        trunk_ = {{{-0.3f, -1, 0}, {0, 0, 1}, {0, 0}},
                  {{0.3f, -1, 0}, {0, 0, 1}, {1, 0}},
                  {{0.3f, 1, 0.2f}, {0, 0, 1}, {1, 1}},
                  {{-0.3f, 1, 0.2f}, {0, 0, 1}, {0, 1}}};
        branch_ = trunk_;
        for (auto& vertex : branch_)
            vertex.pos = {vertex.pos.y, vertex.pos.x + 0.2f, vertex.pos.z + 0.4f};
        leaves_ = trunk_;
        for (auto& vertex : leaves_)
            vertex.pos = {vertex.pos.x * 3, vertex.pos.y * 0.6f + 0.6f, vertex.pos.x - 0.2f};
    }
    void TearDown() override {
        const GLuint names[] = {materials_.albedo, materials_.normal, materials_.surface};
        if (names[0])
            glDeleteTextures(3, names);
        VulkanLockstep::TearDown();
    }

    static GLuint layers(const std::array<std::array<u8, 4>, 4>& texels) {
        GLuint name = 0;
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
        glTextureStorage3D(name, 1, GL_RGBA8, 2, 1, 2);
        glTextureSubImage3D(name, 0, 0, 0, 0, 2, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return name;
    }

    Rhi::AtlasBake command(const RenderResourceRegistry& known, Rhi::AtlasInputs inputs) {
        rgba_.assign(std::size_t{grid * tile} * grid * tile * 4, 0);
        return {known,
                inputs,
                {{{trunk_, indices_, 0, 1, false, false},
                  {branch_, indices_, 1, 0, false, true},
                  {leaves_, indices_, 0, 0, true, true}}},
                grid,
                tile,
                views_,
                rgba_};
    }

    RenderResourceRegistry resources;
    TreeBakeMaterials materials_;
    std::vector<glm::mat4> views_;
    std::vector<Vertex> trunk_, branch_, leaves_;
    std::vector<u32> indices_{0, 1, 2, 0, 2, 3};
    std::vector<u8> rgba_;
};

TEST_F(VulkanAtlas, BakesEveryViewLikeOpenGl) {
    image_tolerance = 1.5f / 255;
    const auto inputs = Rhi::atlas_inputs(resources, materials_);
    lockstep([&] {
        std::string error;
        const auto baked =
            Rhi::current_device().graphics().bake_atlas(command(resources, inputs), error);
        EXPECT_TRUE(baked) << error;
    });
    // Each tile shows its own view of the tree.
    const auto covered = [&](int column, int row) {
        std::size_t count = 0;
        for (int y = 0; y < tile; ++y)
            for (int x = 0; x < tile; ++x)
                count += rgba_[static_cast<std::size_t>(
                             ((row * tile + y) * grid * tile + column * tile + x) * 4 + 3)] != 0;
        return count;
    };
    for (int i = 0; i < grid * grid; ++i)
        EXPECT_GT(covered(i % grid, i / grid), 0u) << "tile " << i;
}

TEST_F(VulkanAtlas, RefusesTheSameCommands) {
    expect_accepted = false;
    const auto inputs = Rhi::atlas_inputs(resources, materials_);
    const auto refuse = [&](const char* what, const auto& spoil) {
        SCOPED_TRACE(what);
        auto bad = command(resources, inputs);
        spoil(bad);
        lockstep([&] {
            std::string error;
            EXPECT_FALSE(Rhi::current_device().graphics().bake_atlas(bad, error));
            EXPECT_EQ(error, "invalid impostor atlas input");
        });
    };
    refuse("short storage", [](auto& bake) { bake.rgba = bake.rgba.first(bake.rgba.size() - 1); });
    refuse("missing view", [](auto& bake) { bake.views = bake.views.first(1); });
    refuse("no such layer", [](auto& bake) { bake.parts[1].layer = 2; });
    refuse("half a triangle",
           [](auto& bake) { bake.parts[2].indices = bake.parts[2].indices.first(4); });
    refuse("no color", [](auto& bake) { bake.inputs.albedo = {}; });
}
} // namespace
