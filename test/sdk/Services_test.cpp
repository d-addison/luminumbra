#include <luminumbra/core/Behavior.h>
#include <luminumbra/core/FieldService.h>
#include <luminumbra/core/OrderedEventBus.h>
#include <luminumbra/core/SimulationClock.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace core = luminumbra::core;
using Bus = core::OrderedEventBus;

TEST(ScheduledEvents, CatchUpReplayPreservesOrderAndCancelledIds) {
    core::SimulationClock clock;
    clock.reset(41);
    Bus original;
    EXPECT_EQ(original.schedule_after(clock, 2, "alarm", "one"), 0u);
    const auto middle = original.schedule_at(43, "alarm", "two");
    EXPECT_EQ(original.schedule_at(43, "alarm", "three"), 2u);
    EXPECT_EQ(original.schedule_at(43, "alarm", "early", -1), 3u);
    ASSERT_TRUE(original.cancel(middle));
    EXPECT_FALSE(original.cancel(middle));
    const auto tail = original.schedule_at(44, "later", "");
    ASSERT_TRUE(original.cancel(tail));
    ASSERT_EQ(original.pending_usage().count, 3u);
    EXPECT_EQ(original.pending_bytes("later"), 0u);
    const auto saved = original.snapshot();
    Bus replay;
    replay.restore(saved);
    EXPECT_EQ(replay.snapshot().events, saved.events);
    EXPECT_EQ(replay.pending_usage().text_bytes, original.pending_usage().text_bytes);
    ASSERT_EQ(clock.advance(2 * clock.fixed_dt()), 2u);
    for (auto* queue : {&original, &replay}) {
        std::vector<std::string> alarms;
        queue->subscribe_when([](const auto& event) { return event.lane == 0; },
                              [&](const auto& event) { alarms.push_back(event.payload); });
        EXPECT_TRUE(queue->drain(42).empty());
        EXPECT_EQ(queue->schedule_after(42, 1, "alarm", "last"), 5u);
        const auto delivered = queue->drain(clock.tick_count());
        ASSERT_EQ(delivered.size(), 4u);
        EXPECT_EQ(delivered[0].payload, "early");
        EXPECT_EQ(delivered[1].payload, "one");
        EXPECT_EQ(delivered[2].payload, "three");
        EXPECT_EQ(delivered[3].payload, "last");
        EXPECT_EQ(alarms, (std::vector<std::string>{"one", "three", "last"}));
        EXPECT_EQ(queue->pending_count(), 0u);
        EXPECT_EQ(queue->pending_usage().text_bytes, 0u);
        EXPECT_EQ(queue->pending_bytes("alarm"), 0u);
    }
}

TEST(ScheduledEvents, InterruptedBatchAndRefusedRestoreAreAtomic) {
    Bus bus;
    const auto future = bus.schedule_at(9, "test", "future");
    const auto due = bus.schedule_at(4, "test", "due");
    auto invalid = bus.snapshot();
    invalid.events.push_back(invalid.events.front());
    EXPECT_THROW(bus.restore(invalid), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(bus.schedule_after(UINT64_MAX, 1, "test", "")),
                 std::overflow_error);
    EXPECT_EQ(bus.pending_count(), 2u);
    EXPECT_EQ(bus.next_sequence(), 2u);

    bus.subscribe([&](const auto&) {
        EXPECT_THROW(static_cast<void>(bus.snapshot()), std::logic_error);
        EXPECT_FALSE(bus.cancel(due));
        EXPECT_TRUE(bus.cancel(future));
        throw std::runtime_error("interrupt");
    });
    EXPECT_THROW(bus.drain(4), std::runtime_error);
    EXPECT_THROW(static_cast<void>(bus.snapshot()), std::logic_error);
    EXPECT_FALSE(bus.cancel(due));
    ASSERT_EQ(bus.drain(4).size(), 1u);
    EXPECT_EQ(bus.pending_usage().count, 0u);
    EXPECT_EQ(bus.pending_bytes("test"), 0u);
}

TEST(BehaviorServices, SaturationAndFirstTerminalTick) {
    struct Device {
        float charge = 1;
        std::uint32_t age = 3;
        std::uint32_t limit = 7;
    } device;
    constexpr core::Resource charge(&Device::charge, 0.0f, 4.0f);
    constexpr core::Lifetime lifetime(&Device::age, &Device::limit);
    EXPECT_THROW(core::Resource(&Device::charge, 3.0f, 2.0f), std::invalid_argument);
    EXPECT_EQ(charge.adjust(device, -10), 0);
    EXPECT_EQ(charge.adjust(device, 100), 4);
    EXPECT_FALSE(lifetime.advance(device, 0));
    EXPECT_EQ(device.age, 3u);
    EXPECT_TRUE(lifetime.advance(device, UINT32_MAX));
    EXPECT_EQ(device.age, 7u);
    device.age = UINT32_MAX;
    EXPECT_TRUE(lifetime.advance(device, 2));
    EXPECT_EQ(device.age, UINT32_MAX);
}

TEST(BehaviorServices, ChoiceTiesAndWorkLimit) {
    core::UtilityChoice choice;
    EXPECT_EQ(choice.selected(), -1);
    EXPECT_FALSE(choice.register_action(-1, 0));
    EXPECT_FALSE(choice.register_action(0, std::numeric_limits<float>::quiet_NaN()));
    for (unsigned id = core::UtilityChoice::MaxActions; id > 0; --id)
        ASSERT_TRUE(choice.register_action(static_cast<int>(id), 0.5f));
    EXPECT_FALSE(choice.register_action(0, 1.0f));
    EXPECT_EQ(choice.selected(), 1);
}

TEST(FieldServices, HeatAndPollutionUseSealedIntegerGrids) {
    core::FieldService fields;
    constexpr std::uint32_t heat = 37;
    constexpr std::uint32_t pollution = 4;
    EXPECT_TRUE(fields.channels().empty());
    EXPECT_EQ(fields.step(), 0u);
    ASSERT_TRUE(fields.register_channel(heat, 3, 2, {.diffusion_shift = 2}));
    ASSERT_TRUE(fields.register_channel(pollution, 1, 1, {.decay_shift = 1, .loss = 1}));
    EXPECT_EQ(fields.channels().begin()->first, pollution);
    auto& grid = fields.channel(heat);
    EXPECT_EQ(grid.adjust(0, 0, 11), 11);
    EXPECT_EQ(fields.channel(pollution).adjust(0, 0, INT32_MAX), 65535);
    EXPECT_EQ(fields.step(), 14u);
    EXPECT_EQ(grid.sample(0, 0), 7u);
    EXPECT_EQ(grid.sample(0, 1), 2u);
    EXPECT_EQ(grid.sample(1, 0), 2u);
    EXPECT_EQ(grid.sample(2, 0), 0u);
    EXPECT_EQ(grid.adjust(0, 0, INT32_MIN), -7);
    EXPECT_EQ(fields.channel(pollution).sample(0, 0), 32767u);
    EXPECT_THROW(static_cast<void>(grid.sample(3, 0)), std::out_of_range);
    EXPECT_FALSE(fields.register_channel(heat, 3, 2, {}));
    EXPECT_EQ(grid.sample(0, 1), 2u);
}

TEST(FieldServices, RejectBeforeAllocationAndEnforceBounds) {
    core::FieldService fields;
    EXPECT_FALSE(fields.register_channel(0, 1, 0, {}));
    EXPECT_FALSE(fields.register_channel(0, SIZE_MAX, 2, {}));
    EXPECT_FALSE(fields.register_channel(0, 1, 1, {.decay_shift = 32}));
    EXPECT_FALSE(fields.register_channel(0, 1, 1, {.diffusion_shift = 1}));
    EXPECT_FALSE(fields.register_channel(0, 1, 1, {.sweeps = 17}));
    for (std::uint32_t id = 0; id < core::FieldService::MaxChannels; ++id) {
        ASSERT_TRUE(fields.register_channel(id, 1, 1, {.sweeps = 0}));
    }
    EXPECT_FALSE(fields.register_channel(100, 1, 1, {}));
    EXPECT_EQ(fields.step(), core::FieldService::MaxChannels);
}
} // namespace
