#include "rendering/rhi/diligent/ComputeStore.h"
#include "rendering/rhi/diligent/DeviceVk.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "rendering/rhi/diligent/GpuTimestamps.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <string>
#include <thread>

// The headless Vulkan device and its timestamps. A software driver is enough.
namespace {
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using VulkanTest::joined;

TEST(RhiVulkanDevice, ReportsTheLiveDeviceAndStaysQuiet) {
    auto made = Vk::DeviceVk::create();
    ASSERT_TRUE(made.device) << joined(made.snapshot);
    const auto& snapshot = made.device->snapshot();
    RecordProperty("capability_report", joined(snapshot));
    VulkanTest::expect_wanted_adapter(snapshot.adapter);
    EXPECT_EQ(snapshot.requested, Rhi::Backend::Vulkan);
    EXPECT_EQ(snapshot.effective, Rhi::Backend::Vulkan);
    EXPECT_EQ(snapshot.failure, Vk::DeviceFailure::None);
    EXPECT_FALSE(snapshot.adapter.name.empty());
    EXPECT_TRUE(Vk::missing_requirements(snapshot.adapter).empty());
    EXPECT_EQ(snapshot.api_major, 1u);
    EXPECT_GE(snapshot.api_minor, 1u);
    EXPECT_FALSE(snapshot.validation) << "validation was not requested";
    EXPECT_FALSE(snapshot.adapter.driver.empty());
    EXPECT_NE(snapshot.adapter.driver_version, 0u);
    EXPECT_NE(snapshot.adapter.feature_bits, 0u);
    // Not every driver tells how much memory is in use. One that does must make sense.
    const auto memory = made.device->memory_use();
    EXPECT_EQ(memory.has_value(), snapshot.adapter.reports_memory_use);
    if (memory) {
        EXPECT_GT(memory->used_bytes, 0u);
        EXPECT_GE(memory->budget_bytes, memory->used_bytes);
        RecordProperty("memory_report", Vk::memory_report(*memory));
    }

    auto target = made.device->create_target("clear", 4, 2, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(target);
    auto* view = target->GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
    auto& context = made.device->context();
    constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    context.SetRenderTargets(1, &view, nullptr, transition);
    constexpr float color[] = {1.0f, 0.0f, 0.2f, 1.0f};
    context.ClearRenderTarget(view, color, transition);
    const auto pixels = made.device->read(*target, 4);
    ASSERT_EQ(pixels.size(), 32u);
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        EXPECT_EQ(std::to_integer<int>(pixels[i]), 255);
        EXPECT_EQ(std::to_integer<int>(pixels[i + 1]), 0);
        EXPECT_EQ(std::to_integer<int>(pixels[i + 2]), 51);
    }
    EXPECT_TRUE(made.device->messages().empty()) << joined(made.device->messages());
}

TEST(RhiVulkanDevice, RunsUnderTheValidationLayerAndCatchesMistakes) {
    auto made = VulkanTest::validated();
    ASSERT_TRUE(made.device) << joined(made.snapshot);
    EXPECT_TRUE(made.device->messages().empty()) << joined(made.device->messages());
    // A wrong claimed layout makes this clear invalid, so silence would mean that
    // the layer is not really watching.
    auto target = made.device->create_target("mistake", 4, 2, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(target);
    target->SetState(Diligent::RESOURCE_STATE_RENDER_TARGET);
    auto* view = target->GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
    constexpr auto none = Diligent::RESOURCE_STATE_TRANSITION_MODE_NONE;
    made.device->context().SetRenderTargets(1, &view, nullptr, none);
    made.device->context().ClearRenderTarget(view, nullptr, none);
    made.device->finish();
    EXPECT_FALSE(made.device->messages().empty());
}

TEST(RhiVulkanDevice, RefusesUnsuitableHardwareAndRecovers) {
    auto made = Vk::DeviceVk::create({.amend_adapters = [](auto& adapters) {
        for (auto& adapter : adapters)
            adapter.compute = false;
    }});
    EXPECT_FALSE(made.device);
    EXPECT_FALSE(made.snapshot.effective);
    EXPECT_EQ(made.snapshot.failure, Vk::DeviceFailure::MissingRequirement);
    ASSERT_FALSE(made.snapshot.refusals.empty());
    EXPECT_NE(made.snapshot.refusals[0].reason.find(made.snapshot.adapter.name), std::string::npos);

    made = Vk::DeviceVk::create({.amend_adapters = [](auto& adapters) {
        adapters.clear();
    }});
    EXPECT_FALSE(made.device);
    EXPECT_FALSE(made.snapshot.effective);
    EXPECT_EQ(made.snapshot.failure, Vk::DeviceFailure::NoAdapter);

    // A refusal holds nothing, so the next request succeeds.
    made = Vk::DeviceVk::create();
    ASSERT_TRUE(made.device) << joined(made.snapshot);
    const auto second = Vk::DeviceVk::create();
    EXPECT_FALSE(second.device);
    EXPECT_FALSE(second.snapshot.effective);
    EXPECT_EQ(second.snapshot.failure, Vk::DeviceFailure::AlreadyActive);
    made.device->finish();
    made.device.reset();
    made = Vk::DeviceVk::create();
    EXPECT_TRUE(made.device) << joined(made.snapshot);
}

TEST(RhiVulkanDevice, RefusesLongIntegersWhereTheAdapterHasNone) {
    constexpr auto source = R"(#version 450 core
#extension GL_ARB_gpu_shader_int64 : require
layout(local_size_x = 1) in;
layout(std430, binding = 0) buffer Words { uint words[]; };
void main() { words[0] = uint((uint64_t(words[0]) * 5ul) >> 32); }
)";
    for (const bool offered : {true, false}) {
        SCOPED_TRACE(offered);
        auto made =
            Vk::DeviceVk::create({.validation = true, .amend_adapters = [&](auto& adapters) {
                                      for (auto& adapter : adapters)
                                          adapter.long_integers = offered;
                                  }});
        ASSERT_TRUE(made.device) << joined(made.snapshot);
        // Every adapter we run on has them. Without them this test shows nothing.
        ASSERT_EQ(made.snapshot.adapter.long_integers, offered);
        {
            Vk::FullscreenDevice draws(*made.device);
            const Rhi::DeviceScope scope(draws);
            Rhi::ResourceTable names;
            const auto program = names.insert<Rhi::ResourceKind::Program>(1);
            std::string error;
            EXPECT_EQ(draws.compute().add_program(
                          program,
                          source,
                          {.name = "long",
                           .buffers = {{0, Rhi::Access::ReadWrite, sizeof(std::uint32_t)}}},
                          error),
                      offered)
                << error;
            EXPECT_EQ(error.find("64-bit") != std::string::npos, !offered) << error;
        }
        VulkanTest::expect_clean(made.device);
    }
}

TEST(RhiVulkanDevice, ConvertsTicksWithoutOverflow) {
    EXPECT_EQ(Vk::ticks_to_ns(5, 0), 0u);
    EXPECT_EQ(Vk::ticks_to_ns(3, 1'000'000'000), 3u);
    EXPECT_EQ(Vk::ticks_to_ns(38'400'001, 19'200'000), 2'000'000'052u);
    // Three years at one tick each nanosecond.
    EXPECT_EQ(Vk::ticks_to_ns(94'608'000'000'000'000, 1'000'000'000), 94'608'000'000'000'000u);
}

TEST(RhiVulkanDevice, TimestampsArriveInOrder) {
    auto made = VulkanTest::validated();
    ASSERT_TRUE(made.device) << joined(made.snapshot);
    auto& device = *made.device;
    Vk::GpuTimestamps timer(device.device(), device.context());
    ASSERT_EQ(timer.supported(), device.snapshot().adapter.timestamps);
    if (!timer.supported()) {
        EXPECT_EQ(timer.counter_bits(), 0u);
        return;
    }
    // Times come back in nanoseconds since the machine started, which soon pass 36 bits.
    EXPECT_EQ(timer.counter_bits(), 64u);
    std::array<Vk::GpuTimestamps::Query, 2> queries{};
    timer.create(queries.data(), 2);
    ASSERT_NE(queries[0], 0u);
    ASSERT_NE(queries[1], 0u);
    EXPECT_NE(queries[0], queries[1]);
    EXPECT_FALSE(timer.available(queries[0])) << "nothing was stamped yet";
    EXPECT_EQ(timer.result(queries[0]), 0u);
    EXPECT_FALSE(timer.available(0));

    auto target = device.create_target("timed", 64, 64, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(target);
    timer.stamp(queries[0]);
    {
        const Vk::DebugScope scope(device.context(), "Timed clear");
        auto* view = target->GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
        constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        device.context().SetRenderTargets(1, &view, nullptr, transition);
        device.context().ClearRenderTarget(view, nullptr, transition);
        device.context().SetRenderTargets(0, nullptr, nullptr, transition);
    }
    timer.stamp(queries[1]);
    device.finish();
    for (int i = 0; i < 200 && !(timer.available(queries[0]) && timer.available(queries[1])); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // The profiler keeps its own copy of the timer.
    const auto copy = timer;
    ASSERT_TRUE(copy.available(queries[0]));
    ASSERT_TRUE(copy.available(queries[1]));
    EXPECT_GT(copy.result(queries[0]), 0u);
    EXPECT_GE(copy.result(queries[1]), copy.result(queries[0]));
    timer.destroy(queries.data(), 2);
    EXPECT_FALSE(copy.available(queries[0]));
    EXPECT_TRUE(device.messages().empty()) << joined(device.messages());
}
} // namespace
