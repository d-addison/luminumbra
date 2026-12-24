// Volk declares the Vulkan functions that Diligent loaded. It must come first.
#include "volk.h"

#include "rendering/rhi/AsyncReadbackRing.h"
#include "rendering/rhi/Compute.h"
#include "rhi_vulkan_pass_fixture.h"

#include <utility>

// What happens when the graphics card stops working. Vulkan cannot be told to lose a device,
// so these tests put the driver's answer in its place.
namespace {
using namespace VulkanTest;

VkResult VKAPI_CALL answer_lost(VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence) {
    return VK_ERROR_DEVICE_LOST;
}
VkResult VKAPI_CALL answer_no_memory(VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

// Only around calls that submit nothing real: the device behind the answer still works.
class DriverSays {
public:
    explicit DriverSays(PFN_vkQueueSubmit answer)
        : real_(std::exchange(vkQueueSubmit, answer)) {}
    ~DriverSays() {
        vkQueueSubmit = real_;
    }
    DriverSays(const DriverSays&) = delete;
    DriverSays& operator=(const DriverSays&) = delete;

private:
    PFN_vkQueueSubmit real_;
};

TEST(RhiVulkanLoss, BelievesTheDriverAndStops) {
    auto made = VulkanTest::validated();
    ASSERT_TRUE(made.device) << joined(made.snapshot);
    auto& device = *made.device;
    auto target = device.create_target("lost", 4, 4, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(target);
    EXPECT_TRUE(device.working());
    EXPECT_EQ(device.read(*target, 4).size(), 64u);
    {
        const DriverSays full(answer_no_memory);
        EXPECT_TRUE(device.working()) << "a failed allocation does not lose the device";
    }
    {
        const DriverSays lost(answer_lost);
        EXPECT_FALSE(device.working());
    }
    EXPECT_NE(device.loss().find("VK_ERROR_DEVICE_LOST"), std::string::npos);
    // The driver answers normally again. The device must not come back to life.
    EXPECT_FALSE(device.working());
    device.lose("a later reason");
    EXPECT_NE(device.loss().find("VK_ERROR_DEVICE_LOST"), std::string::npos);
    EXPECT_TRUE(device.read(*target, 4).empty());
    device.finish();

    // Recovery makes a new device after the old one is gone.
    target.Release();
    VulkanTest::expect_clean(made.device);
    auto next = VulkanTest::validated();
    ASSERT_TRUE(next.device) << joined(next.snapshot);
    EXPECT_TRUE(next.device->working());
    EXPECT_TRUE(next.device->loss().empty());
    VulkanTest::expect_clean(next.device);
}

using RhiVulkanLossPass = RhiVulkanPass;

TEST_F(RhiVulkanLossPass, RefusesWorkAndDropsPendingReadbacks) {
    const auto destination = output("loss.destination");
    auto picture =
        vulkan->create_target("picture", width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(picture);
    clear(*picture, 1);
    const auto source = Resources::import_target(registry, "loss.source", 1);
    draws->bind_target(source, *picture);
    const Rhi::Blit copy{registry, source, destination, {width, height}, {width, height}};
    ASSERT_TRUE(draws->graphics().present(copy)) << draws->last_refusal();
    EXPECT_TRUE(draws->loss().empty());

    constexpr std::array<std::uint32_t, 4> sample{1, 2, 3, 4};
    Rhi::StorageBuffer names;
    ASSERT_TRUE(names.allocate(sizeof(sample), "Samples", Rhi::BufferUsage::ReadbackSource));
    const auto samples = names.handle();
    ASSERT_TRUE(draws->compute().create_buffer(samples,
                                               sizeof(sample),
                                               Rhi::BufferUsage::ReadbackSource,
                                               "Samples",
                                               std::as_bytes(std::span(sample))));
    {
        const Rhi::DeviceScope scope(*draws);
        Rhi::AsyncReadbackRing ring;
        ASSERT_TRUE(ring.ensure(sizeof(sample)));
        const auto send = [&](std::uint64_t tag) {
            const bool sent = ring.begin() && ring.copy_region(samples, 0, 0, sizeof(sample));
            if (sent)
                ring.submit(tag);
            return sent;
        };
        const void* data = nullptr;
        std::size_t size = 0;
        std::uint64_t tag = 0;
        ASSERT_TRUE(send(1));
        vulkan->finish();
        ASSERT_TRUE(ring.consume(&data, &size, &tag));
        EXPECT_EQ(tag, 1u);

        // The second sample is complete in memory, yet nothing may hand it out.
        ASSERT_TRUE(send(2));
        vulkan->finish();
        vulkan->lose("removed by the test");
        EXPECT_FALSE(ring.poll());
        EXPECT_FALSE(ring.consume(&data, &size, &tag));
        EXPECT_FALSE(ring.begin() && ring.copy_region(samples, 0, 0, sizeof(sample)));
        EXPECT_EQ(Rhi::current_device().loss(), "removed by the test");
    }
    const auto before = draws->draws();
    EXPECT_FALSE(draws->graphics().present(copy));
    EXPECT_NE(draws->last_refusal().find("removed by the test"), std::string::npos);
    EXPECT_EQ(draws->draws(), before);
}
} // namespace
