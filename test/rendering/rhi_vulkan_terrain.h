#pragma once

#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/rhi/TerrainPool.h"
#include "luminumbra_client/rendering/rhi/diligent/TerrainOcclusion.h"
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
        add(origin, corners);
    }
    // A flat wall that spans both ways from its middle.
    void add_wall(glm::vec3 middle, glm::vec3 right, glm::vec3 up) {
        const auto normal = glm::normalize(glm::cross(right, up));
        add(middle,
            {{{-right - up, normal, 3},
              {right - up, normal, 3},
              {right + up, normal, 3},
              {up - right, normal, 3}}});
    }
    void add(glm::vec3 origin, const std::array<Luminumbra::VoxelVertex, 4>& corners) {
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

// A stream for each device that leaves out what the depth pyramid hides, and what the one
// on Vulkan decided.
class CullingStreams {
public:
    void prepare(Rhi::DiligentBackend::FullscreenDevice& device, Rhi::TerrainStream& opengl) {
        opengl_ = &opengl;
        ASSERT_TRUE(opengl.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT));
        {
            const Rhi::DeviceScope scope(device);
            Rhi::TerrainStream usual;
            ASSERT_TRUE(usual.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT)) << "as the client asks";
        }
        auto culling = std::make_unique<Rhi::DiligentBackend::TerrainOcclusionVk>(device);
        ASSERT_TRUE(culling->prepare(LUMINUMBRA_SOURCE_ROOT));
        culling_ = culling.get();
        vulkan.adopt_occlusion(std::move(culling));
    }
    void begin(const Rhi::TerrainStream::OcclusionView& view) {
        opengl_->begin_occlusion(view);
        vulkan.begin_occlusion(view);
    }

    // Of the last culled stream: chunks that the frame before hid, and how many of them
    // the depth of this frame shows after all.
    std::size_t hidden(Vk::DeviceVk& device, std::size_t chunks) const {
        const auto items = read<Rhi::TerrainCandidate>(device, culling_->candidates());
        EXPECT_GE(items.size(), chunks);
        return static_cast<std::size_t>(
            std::ranges::count_if(std::span(items).first(std::min(chunks, items.size())),
                                  [](const auto& item) { return item.deferred != 0; }));
    }
    // Draws that the last step left in the first block.
    std::size_t left(Vk::DeviceVk& device) const {
        const auto words = read<std::uint32_t>(device, culling_->counts());
        const auto at = Rhi::terrain_count_offset(0) / sizeof(std::uint32_t);
        EXPECT_GT(words.size(), at);
        return words.size() > at ? words[at] : 0;
    }

    void clear() {
        vulkan.adopt_occlusion(nullptr);
        culling_ = nullptr;
    }

    Rhi::TerrainStream vulkan;

private:
    template<class Record>
    static std::vector<Record> read(Vk::DeviceVk& device, Diligent::IBuffer* buffer) {
        EXPECT_NE(buffer, nullptr) << "nothing was culled";
        if (!buffer)
            return {};
        const auto bytes = device.read(*buffer);
        std::vector<Record> records(bytes.size() / sizeof(Record));
        std::memcpy(records.data(), bytes.data(), records.size() * sizeof(Record));
        return records;
    }
    Rhi::TerrainStream* opengl_ = nullptr;
    Rhi::DiligentBackend::TerrainOcclusionVk* culling_ = nullptr;
};
} // namespace VulkanTest
