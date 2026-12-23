#pragma once

#include "../core/OrderedEventBus.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::simulation {

// Ground delivery has its own JSON budget and codec. The shared sequence cursor
// orders both sources after a restore.
inline bool IsGroundNotification(std::string_view topic) noexcept {
    return topic == "ground.spawned" || topic == "ground.despawned";
}

struct SimulationEvent {
    std::uint64_t tick = 0;
    std::int32_t lane = 0;
    std::uint64_t sequence = 0;
    std::string topic;
    std::string payload;

    static bool separate_budget(std::string_view topic) noexcept {
        return IsGroundNotification(topic);
    }
    [[nodiscard]] std::string canonical_bytes() const;
    [[nodiscard]] std::size_t canonical_size() const;
};

using core::PendingEventUsage;
class OrderedEventBus : public core::BasicOrderedEventBus<SimulationEvent> {
public:
    OrderedEventBus()
        : BasicOrderedEventBus(false) {}
};

struct EventBusReplayResult {
    bool passed = false;
    std::string checksum;
    std::vector<SimulationEvent> delivered_events;
};

std::vector<SimulationEvent> make_eventbus_order_fixture();
EventBusReplayResult replay_eventbus_order_fixture();
std::string eventbus_order_checksum(const std::vector<SimulationEvent>& events);
std::vector<std::string> describe_event_order(const std::vector<SimulationEvent>& events);

} // namespace luminumbra::simulation
