#include "rhi_vulkan_terrain.h"

#include "luminumbra_client/rendering/passes/ShadowPass.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"
#include "luminumbra_client/rendering/rhi/SceneStorage.h"

#include <glm/gtc/matrix_transform.hpp>

#include <cstring>

// Meshes of the ground and the water in the memory of the Vulkan device, with nothing
// copied from OpenGL.
namespace VulkanTest {
namespace {
using Luminumbra::VoxelVertex;
using Pool = Rhi::TerrainPool;

struct Patch {
    std::vector<VoxelVertex> vertices;
    std::vector<std::uint32_t> indices;
};

Patch patch(float seed, std::uint32_t triangles) {
    Patch result;
    for (std::uint32_t i = 0; i < triangles * 3; ++i) {
        const auto at = seed + float(i);
        result.vertices.push_back({{at, at + .25f, at + .5f}, {0, 1, seed}, i % 7});
        result.indices.push_back(triangles * 3 - 1 - i);
    }
    return result;
}

class RhiVulkanGround : public RhiVulkanPass {
protected:
    template<class T>
    std::vector<T> part(Diligent::IBuffer* buffer, std::size_t first, std::size_t count) {
        EXPECT_TRUE(buffer);
        if (!buffer)
            return {};
        const auto all = vulkan->read(*buffer);
        EXPECT_GE(all.size(), (first + count) * sizeof(T));
        std::vector<T> result(count);
        if (all.size() >= (first + count) * sizeof(T))
            std::memcpy(result.data(), all.data() + first * sizeof(T), count * sizeof(T));
        return result;
    }
    void expect_mesh(Rhi::GeometryHandle mesh,
                     std::size_t first_vertex,
                     std::size_t first_index,
                     const Patch& wanted) {
        const auto vertices =
            part<VoxelVertex>(draws->vertex_buffer(mesh), first_vertex, wanted.vertices.size());
        ASSERT_EQ(vertices.size(), wanted.vertices.size());
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            EXPECT_EQ(vertices[i].position, wanted.vertices[i].position) << i;
            EXPECT_EQ(vertices[i].normal, wanted.vertices[i].normal) << i;
            EXPECT_EQ(vertices[i].material_id, wanted.vertices[i].material_id) << i;
        }
        EXPECT_EQ(
            part<std::uint32_t>(draws->index_buffer(mesh), first_index, wanted.indices.size()),
            wanted.indices);
    }
    void expect_slice(const Pool& pool, std::uint32_t id, const Patch& wanted) {
        const auto& slice = pool.allocation(id);
        expect_mesh(
            pool.allocation_handle(id).geometry, slice.vertex_offset, slice.index_offset, wanted);
    }
    static std::uint32_t add(Pool& pool, const Patch& mesh) {
        return pool.allocate(mesh.vertices.data(),
                             static_cast<std::uint32_t>(mesh.vertices.size()),
                             mesh.indices.data(),
                             static_cast<std::uint32_t>(mesh.indices.size()),
                             "ground");
    }
};

TEST_F(RhiVulkanGround, KeepsUpdatesAndReusesChunks) {
    const Rhi::DeviceScope scope(*draws);
    Pool pool;
    const auto low = patch(1, 20), high = patch(300, 30), changed = patch(-50, 25);
    const auto first = add(pool, low), second = add(pool, high);
    ASSERT_NE(first, Pool::kInvalid);
    ASSERT_NE(second, Pool::kInvalid);
    ASSERT_EQ(pool.block_count(), 1u);
    expect_slice(pool, first, low);
    expect_slice(pool, second, high);

    const auto old = pool.allocation_handle(first);
    const auto freed = pool.allocation(first).vertex_offset;
    pool.mark_submitted(0);
    const auto moved = pool.update(old,
                                   changed.vertices.data(),
                                   static_cast<std::uint32_t>(changed.vertices.size()),
                                   changed.indices.data(),
                                   static_cast<std::uint32_t>(changed.indices.size()),
                                   "ground");
    ASSERT_NE(moved, Pool::kInvalid);
    EXPECT_FALSE(pool.resolve(old)) << "the old generation is gone";
    expect_slice(pool, moved, changed);
    expect_slice(pool, second, high);
    EXPECT_EQ(pool.retired_count(), 0u) << "the device orders the copies itself";
    const auto again = add(pool, low);
    ASSERT_NE(again, Pool::kInvalid);
    EXPECT_EQ(pool.allocation(again).vertex_offset, freed);
    expect_slice(pool, again, low);

    const auto block = pool.allocation_handle(second).geometry;
    EXPECT_TRUE(Rhi::PassResources::owner(block));
    pool.destroy();
    EXPECT_FALSE(Rhi::PassResources::owner(block));
    EXPECT_FALSE(draws->vertex_buffer(block));
}

TEST_F(RhiVulkanGround, RefusesWhatDoesNotFit) {
    auto& device = *draws->resources();
    const auto mesh = patch(1, 2);
    const auto ground = device.create_ground(8, 7);
    ASSERT_TRUE(ground);
    EXPECT_FALSE(device.create_ground(0, 6));
    EXPECT_FALSE(device.create_ground(6, 0));
    EXPECT_TRUE(device.write(ground, 2, mesh.vertices, 1, mesh.indices));
    expect_mesh(ground, 2, 1, mesh);
    EXPECT_FALSE(device.write(ground, 3, mesh.vertices, 0, mesh.indices));
    EXPECT_FALSE(device.write(ground, 0, mesh.vertices, 2, mesh.indices));
    EXPECT_FALSE(device.write(ground, ~0u, mesh.vertices, 0, mesh.indices));
    EXPECT_FALSE(device.write(ground, 0, {}, 0, mesh.indices));
    expect_mesh(ground, 2, 1, mesh);
    device.release(ground);
    EXPECT_FALSE(device.write(ground, 0, mesh.vertices, 0, mesh.indices));
}

TEST_F(RhiVulkanGround, ReplacesAndUnloadsWater) {
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    Rhi::SceneStorage scene(own);
    std::size_t created = 0, grown = 0, reused = 0, failures = 0;
    const auto upload = [&](const Patch& mesh, std::uint32_t version) {
        Rhi::ChunkMeshPayload payload;
        payload.vertices = mesh.vertices;
        payload.indices = mesh.indices;
        payload.mesh_version = version;
        scene.upload_water_mesh(
            7, {0, 0, 0}, payload, false, false, {created, grown, reused, failures});
    };
    const auto low = patch(1, 4), high = patch(90, 9);
    const auto empty_revision = scene.water_revision();
    upload(low, 1);
    ASSERT_EQ(scene.water.size(), 1u);
    const auto first_revision = scene.water_revision();
    EXPECT_NE(empty_revision, first_revision);
    const auto first = scene.water.at(7).geometry;
    EXPECT_TRUE(own.valid(first));
    expect_mesh(first, 0, 0, low);
    upload(high, 2);
    const auto second_revision = scene.water_revision();
    EXPECT_NE(first_revision, second_revision);
    const auto second = scene.water.at(7).geometry;
    EXPECT_NE(first, second);
    EXPECT_FALSE(own.valid(first));
    EXPECT_EQ(scene.water.at(7).element_count, high.indices.size());
    expect_mesh(second, 0, 0, high);
    EXPECT_EQ(created, 2u);
    EXPECT_EQ(grown + reused + failures, 0u);
    scene.unload_water(7);
    EXPECT_NE(second_revision, scene.water_revision());
    EXPECT_TRUE(scene.water.empty());
    EXPECT_FALSE(own.valid(second));
    EXPECT_FALSE(draws->vertex_buffer(second));

    upload(low, 3);
    const auto retained_revision = scene.water_revision();
    vulkan->lose("removed by the test");
    upload(high, 4);
    EXPECT_EQ(retained_revision, scene.water_revision());
    EXPECT_EQ(failures, 1u);
    EXPECT_EQ(scene.water.at(7).mesh_version, 3u) << "the old water stays";
}

TEST_F(RhiVulkanGround, RefusesChunksOnALostDevice) {
    const Rhi::DeviceScope scope(*draws);
    Pool pool;
    const auto mesh = patch(1, 4);
    const auto kept = add(pool, mesh);
    ASSERT_NE(kept, Pool::kInvalid);
    vulkan->lose("removed by the test");
    EXPECT_EQ(add(pool, mesh), Pool::kInvalid);
    EXPECT_EQ(pool.update(pool.allocation_handle(kept),
                          mesh.vertices.data(),
                          static_cast<std::uint32_t>(mesh.vertices.size()),
                          mesh.indices.data(),
                          static_cast<std::uint32_t>(mesh.indices.size()),
                          "ground"),
              Pool::kInvalid);
    EXPECT_TRUE(pool.resolve(pool.allocation_handle(kept)));
}

// The whole shadow pass on each device by itself, from the ground to the depth it leaves.
TEST_F(RhiVulkanGround, CastsTheSameShadowsWithoutOpenGl) {
    constexpr unsigned side = 32;
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_CULL_FACE); // As in the client, which other devices take for granted.
    const auto cast = [&](auto&& read) {
        RenderResourceRegistry own;
        ShadowPass pass;
        pass.shadow_map().resolution = side;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.init_shadow_map(own)) << draws->last_refusal();
        TerrainChunks ground;
        // They face away from the light, because only such ground casts.
        ASSERT_NO_FATAL_FAILURE(ground.add_wall({-.4f, 0, .2f}, {-.4f, 0, .1f}, {0, .4f, .05f}));
        ASSERT_NO_FATAL_FAILURE(ground.add_wall({.4f, .2f, -.5f}, {-.3f, 0, .1f}, {0, .3f, 0}));
        ShadowPassInput input;
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
            input.light_space_matrices.push_back(
                glm::translate(glm::mat4(1), glm::vec3(.1f * float(i), -.05f * float(i), .1f)));
        input.submit_terrain = [&](const glm::vec4*) {
            ground.stream.submit(ground.pool, ground.submission());
            return TerrainSubmitStats{};
        };
        RenderContext context;
        context.frame_index = input.frame_index = 1;
        pass.execute_external(context, input);
        read(own, pass.shadow_map().targets);
        ground.pool.destroy();
        pass.reset_shader();
        pass.destroy_shadow_map(own);
    };
    constexpr std::size_t texels = std::size_t{side} * side;
    std::vector<float> expected(texels * ShadowMap::CASCADE_COUNT);
    ASSERT_NO_FATAL_FAILURE(cast([&](RenderResourceRegistry& own, const auto& targets) {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTextureImage(Resources::name(own, targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(expected.size() * sizeof(float)),
                          expected.data());
    }));
    ASSERT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    ASSERT_GT(std::ranges::count_if(expected, [](float z) { return z < 1; }), 0);

    std::vector<float> actual;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_NO_FATAL_FAILURE(cast([&](RenderResourceRegistry&, const auto& targets) {
            auto* image = draws->texture(targets.depth);
            auto* tint = draws->texture(targets.tint);
            ASSERT_TRUE(image && tint);
            for (unsigned layer = 0; layer < ShadowMap::CASCADE_COUNT; ++layer) {
                const auto raw = vulkan->read(*image, sizeof(float), 0, layer);
                ASSERT_EQ(raw.size(), texels * sizeof(float));
                actual.resize(actual.size() + texels);
                std::memcpy(&actual[texels * layer], raw.data(), raw.size());
                const auto white = vulkan->read(*tint, 4, 0, layer);
                ASSERT_EQ(white.size(), texels * 4);
                EXPECT_TRUE(std::ranges::all_of(white, [](std::byte channel) {
                    return channel == std::byte{255};
                })) << "light must pass where there is no colored glass";
            }
        }));
    }
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i)
        ASSERT_NEAR(actual[i], expected[i], 4e-3f)
            << "x " << i % side << " y " << i / side % side << " cascade " << i / texels;
}
} // namespace
} // namespace VulkanTest
