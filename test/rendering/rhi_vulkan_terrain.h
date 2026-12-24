#pragma once

#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/rhi/TerrainPool.h"
#include "luminumbra_common/world/Chunk.h"

namespace VulkanTest {

// Chunks with different ground in the real pool, submitted by the real stream.
struct TerrainChunks {
    // A sloped square whose material changes along it.
    void add(glm::vec3 origin, float size, std::uint32_t material) {
        const std::array<Luminumbra::VoxelVertex, 4> corners{
            {{{-size, -size, 0}, {0, 0, 1}, material},
             {{size, -size, .1f}, {0, .6f, .8f}, material},
             {{size, size, .2f}, {.6f, 0, .8f}, material + 1},
             {{-size, size, .1f}, {0, 0, 1}, material + 1}}};
        constexpr std::array<std::uint32_t, 6> order{0, 1, 2, 0, 2, 3};
        const auto id = pool.allocate(corners.data(), 4, order.data(), 6, "vulkan.test");
        ASSERT_NE(id, Rhi::TerrainPool::kInvalid);
        const auto& slice = pool.allocation(id);
        ASSERT_EQ(slice.block_index, 0u);
        commands.push_back({6,
                            1,
                            slice.index_offset,
                            slice.vertex_offset,
                            static_cast<std::uint32_t>(commands.size())});
        residents.push_back(pool.allocation_handle(id));
        origins.emplace_back(origin, 0);
        per_block = {commands.size()};
    }
    Rhi::TerrainStream::Submission submission() const {
        return {commands, origins, residents, per_block};
    }

    Rhi::TerrainPool pool;
    Rhi::TerrainStream stream;
    std::vector<Rhi::TerrainStream::Command> commands;
    std::vector<Rhi::TerrainPool::AllocationHandle> residents;
    std::vector<Luminumbra::Vec4> origins;
    std::array<std::size_t, 1> per_block{};
};
} // namespace VulkanTest
