#include "luminumbra_common/persistence/SimulationPendingState.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace P = Luminumbra::Persistence;

TEST(SimulationPendingStateTest, RefusalDoesNotConsumeASequence) {
    P::SimulationPendingState::Bus bus;
    bus.set_durable(true);
    EXPECT_THROW((void)bus.publish(100, "topic", std::string(8u * 1024u * 1024u, 'x')),
                 std::length_error);
    EXPECT_EQ(bus.next_sequence(), 0u);
    EXPECT_EQ(bus.pending_count(), 0u);
}
TEST(SimulationPendingStateTest, FutureQueueAccountingOnlyVisitsReplacedRecords) {
    P::SimulationPendingState::Bus bus;
    bus.set_durable(true);
    std::vector<luminumbra::simulation::SimulationEvent> events;
    for (std::uint64_t i = 0; i < 128; ++i)
        events.push_back({100, 0, i, "topic", "xyz"});
    const auto before = bus.drain_work().replacement_records;
    auto batch = luminumbra::simulation::OrderedEventBus::prepare_pending(std::move(events), 128);
    bus.install_pending(std::move(batch));
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u);
    for (std::uint64_t tick = 1; tick <= 8; ++tick)
        bus.drain_without_capture(tick);
    EXPECT_EQ(bus.drain_work().replacement_records - before, 128u);
    EXPECT_EQ(bus.pending_usage().count, 128u);
    bus.publish(9, "a", "b");
    bus.subscribe([](const auto& event) {
        if (event.topic == "a")
            throw std::runtime_error("injected callback failure");
    });
    EXPECT_THROW((void)bus.drain(9), std::runtime_error);
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u + 2u);
    bus.drain_without_capture(9);
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u);
    bus.drain_without_capture(100);
    EXPECT_EQ(bus.pending_usage().count, 0u);
    EXPECT_EQ(bus.pending_usage().text_bytes, 0u);
    EXPECT_EQ(bus.drain_work().replacement_records - before, 128u);
}

TEST(SimulationPendingStateTest, CodecPreservesBinaryPayloadAndRefusesAmbiguousOrders) {
    P::SimulationPendingState input;
    input.next_sequence = 3;
    input.events = {{5, 1, 0, "a", "one"}, {5, -1, 2, "b", std::string("a\0\xff", 3)}};
    const auto bytes = input.encode();
    P::SimulationPendingState loaded;
    std::string error;
    ASSERT_TRUE(P::SimulationPendingState::decode(bytes, loaded, error)) << error;
    ASSERT_EQ(loaded.events.size(), 2u);
    EXPECT_EQ(loaded.events.front().payload, input.events.back().payload);
    EXPECT_EQ(loaded.encode(), bytes);
    EXPECT_FALSE(P::SimulationPendingState::decode(bytes.substr(1), loaded, error));
    EXPECT_EQ(loaded.encode(), bytes);
    input.events.back().sequence = 0;
    EXPECT_THROW((void)input.encode(), std::invalid_argument);
    input.events.back().sequence = 3;
    EXPECT_THROW((void)input.encode(), std::invalid_argument);
}
} // namespace
