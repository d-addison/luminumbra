#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/ImpostorBake.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"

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

    TreeBakeMaterials materials_;
    std::vector<glm::mat4> views_;
    std::vector<Vertex> trunk_, branch_, leaves_;
    std::vector<u32> indices_{0, 1, 2, 0, 2, 3};
    std::vector<u8> rgba_;
};

TEST_F(VulkanAtlas, BakesEveryViewLikeOpenGl) {
    image_tolerance = 1.5f / 255;
    const auto inputs = Rhi::atlas_inputs(registry, materials_);
    lockstep([&] {
        std::string error;
        const auto baked =
            Rhi::current_device().graphics().bake_atlas(command(registry, inputs), error);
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

// The way of the client: every map and both results stay on the device.
TEST_F(VulkanAtlas, BakesFromAndIntoItsOwnImages) {
    // Two layers of two by two texels for each map, read smoothly and repeated.
    using Texels = std::array<std::array<u8, 4>, 8>;
    const auto texels = [](unsigned seed, bool holes) {
        Texels result;
        for (unsigned i = 0; i < result.size(); ++i)
            result[i] = {static_cast<u8>(60 + (i * 47 + seed * 31) % 190),
                         static_cast<u8>(60 + (i * 83 + seed * 17) % 190),
                         static_cast<u8>(60 + (i * 29 + seed * 59) % 190),
                         static_cast<u8>(holes && i % 3 == 1 ? 0 : 255)};
        return result;
    };
    // The shared maps, then those of the leaves alone.
    const std::array maps{texels(1, true),
                          texels(2, false),
                          texels(3, false),
                          texels(4, true),
                          texels(5, false),
                          texels(6, false)};
    const auto arrange = [](Rhi::AtlasBake& bake, const Rhi::AtlasInputs& page) {
        bake.parts[1].absent = true;
        bake.parts[2].maps = page;
        bake.parts[2].transmitted_light = 0.5f;
        bake.leaf_light = true;
    };
    std::string error;

    std::array<GLuint, 6> names{};
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 6, names.data());
    for (std::size_t i = 0; i < names.size(); ++i) {
        glTextureStorage3D(names[i], 1, GL_RGBA8, 2, 2, 2);
        glTextureSubImage3D(
            names[i], 0, 0, 0, 0, 2, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, maps[i].data());
        glTextureParameteri(names[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTextureParameteri(names[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTextureParameterf(names[i], GL_TEXTURE_MAX_ANISOTROPY, 8);
    }
    TreeBakeMaterials named;
    named.albedo = names[0], named.normal = names[1], named.surface = names[2];
    StaticModelTex named_page;
    named_page.mapNames = {names[3], names[4], names[5]};
    auto reference = command(registry, Rhi::atlas_inputs(registry, named));
    arrange(reference, Rhi::atlas_page(registry, 2, named_page));
    const auto expected = Rhi::current_device().graphics().bake_atlas(reference, error);
    ASSERT_TRUE(expected) << error;
    const auto colors = rgba_;
    auto normals = rgba_;
    ASSERT_TRUE(expected.read_normal_rgb(normals, true));
    glDeleteTextures(6, names.data());

    const Rhi::DeviceScope scope(*draws);
    auto* device = Rhi::PassResources::current();
    ASSERT_TRUE(device);
    std::array<Rhi::TextureHandle, 6> kept_maps;
    for (std::size_t i = 0; i < maps.size(); ++i) {
        kept_maps[i] = device->create_layers(
            {.side = 2, .layers = 2, .format = Rhi::StorageFormat::RGBA8Unorm}, "maps");
        const auto bytes = std::as_bytes(std::span(maps[i]));
        for (u32 layer = 0; layer < 2; ++layer)
            ASSERT_TRUE(device->write(kept_maps[i], 0, layer, bytes.subspan(layer * 16, 16)));
    }
    TreeBakeMaterials stored;
    stored.images = {kept_maps[0], kept_maps[1], kept_maps[2]};
    StaticModelTex stored_page;
    stored_page.maps = {kept_maps[3], kept_maps[4], kept_maps[5]};
    RenderResourceRegistry own;
    auto bake = command(own, Rhi::atlas_inputs(own, stored));
    EXPECT_EQ(bake.inputs.albedo, kept_maps[0]);
    arrange(bake, Rhi::atlas_page(own, 2, stored_page));
    auto baked = draws->graphics().bake_atlas(bake, error);
    ASSERT_TRUE(baked) << error;
    ImpostorAtlasTextures result;
    baked.release_to(result);
    EXPECT_FALSE(baked);
    result.ok = true;
    result.grid = grid;
    result.alpha_coverage.state = ImpostorCoverageState::Accepted;
    ASSERT_TRUE(result.drawable());
    const auto expect_like = [&](Rhi::TextureHandle handle, const std::vector<u8>& want) {
        const auto got = vulkan->read(*draws->texture(handle), 4);
        ASSERT_EQ(got.size(), want.size());
        std::size_t drawn = 0, apart = 0;
        for (std::size_t i = 0; i < want.size(); ++i) {
            drawn += want[i] != 0;
            apart += std::abs(std::to_integer<int>(got[i]) - int(want[i])) > 3;
        }
        EXPECT_GT(drawn, want.size() / 20);
        // Only the edges of the holes may fall on the other side.
        EXPECT_LT(apart * 100, drawn);
    };
    ASSERT_NO_FATAL_FAILURE(expect_like(result.albedoImage, colors));
    ASSERT_NO_FATAL_FAILURE(expect_like(result.normalImage, normals));

    const auto image = result.albedoImage;
    const auto kept = result.adopt(own, grid * tile);
    EXPECT_TRUE(own.valid(kept.albedo));
    EXPECT_FALSE(result.albedoImage);
    own.reset();
    EXPECT_FALSE(draws->texture(image));
    for (const auto map : kept_maps)
        device->release(map);
}

TEST_F(VulkanAtlas, RefusesTheSameCommands) {
    expect_accepted = false;
    const auto inputs = Rhi::atlas_inputs(registry, materials_);
    const auto refuse = [&](const char* what, const auto& spoil) {
        SCOPED_TRACE(what);
        auto bad = command(registry, inputs);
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
