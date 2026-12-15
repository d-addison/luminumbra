#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace luminumbra::simulation {

struct SimulationEvent {
    std::uint64_t tick = 0;
    std::int32_t lane = 0;
    std::uint64_t sequence = 0;
    std::string topic;
    std::string payload;

    [[nodiscard]] std::string canonical_bytes() const;
    [[nodiscard]] std::size_t canonical_size() const;
};

// Ground delivery has its own JSON budget and codec. The shared sequence cursor
// orders both sources after a restore.
inline bool IsGroundNotification(std::string_view topic) noexcept {
    return topic == "ground.spawned" || topic == "ground.despawned";
}

struct PendingEventUsage {
    static constexpr std::size_t kMaxEvents = 16384;
    static constexpr std::size_t kMaxTextBytes = 8u * 1024u * 1024u;
    std::size_t count = 0;
    std::size_t text_bytes = 0;

    // Refuse before consuming a sequence or changing either total.
    void add(std::string_view topic, std::string_view payload);
};

struct EventBusReplayResult {
    bool passed = false;
    std::string checksum;
    std::vector<SimulationEvent> delivered_events;
};

class OrderedEventBus {
    struct PendingEvent;

public:
    // Prepared once at a load boundary. Swapping into a live bus cannot allocate
    // or dispatch callbacks. Ordinary ticks never replace the queue.
    class PreparedBatch {
        friend class OrderedEventBus;
        std::vector<PendingEvent> events;
        std::map<std::string, std::size_t, std::less<>> bytes;
        PendingEventUsage usage;
        std::uint64_t cursor = 0;
    };
    [[nodiscard]] static PreparedBatch prepare_pending(std::vector<SimulationEvent> events,
                                                       std::uint64_t next_sequence,
                                                       bool durable = true);
    void install_pending(PreparedBatch batch) noexcept;
    void set_durable(bool enabled);
    [[nodiscard]] PendingEventUsage pending_usage() const noexcept {
        return usage_;
    }

    using Handler = std::function<void(const SimulationEvent&)>;

    // Throws std::overflow_error without mutation when the sequence cursor is exhausted.
    std::uint64_t
    publish(std::uint64_t tick, std::string topic, std::string payload, std::int32_t lane = 0);
    // Aborted delivery retains per-event handler progress. A throwing handler counts as invoked;
    // retry resumes with the next handler, then finishes the batch before sorting publications
    // from callbacks into the next batch.
    std::vector<SimulationEvent> drain(std::uint64_t inclusive_tick,
                                       const std::function<bool()>& continue_delivery = {});
    // A concrete continuation is checked before each handler without type erasure.
    // It must be callable; the nullable overload above retains empty-function semantics.
    template<typename ContinueDelivery>
        requires(std::is_class_v<ContinueDelivery> &&
                 !std::is_base_of_v<std::function<bool()>, ContinueDelivery> &&
                 std::is_invocable_r_v<bool, const ContinueDelivery&>)
    std::vector<SimulationEvent> drain(std::uint64_t inclusive_tick,
                                       const ContinueDelivery& continue_delivery) {
        return drain_impl<true>(inclusive_tick, continue_delivery);
    }

    // Delivers with the same ordering and retry semantics, without copying completed events.
    void drain_without_capture(std::uint64_t inclusive_tick,
                               const std::function<bool()>& continue_delivery = {});
    template<typename ContinueDelivery>
        requires(std::is_class_v<ContinueDelivery> &&
                 !std::is_base_of_v<std::function<bool()>, ContinueDelivery> &&
                 std::is_invocable_r_v<bool, const ContinueDelivery&>)
    void drain_without_capture(std::uint64_t inclusive_tick,
                               const ContinueDelivery& continue_delivery) {
        drain_impl<false>(inclusive_tick, continue_delivery);
    }

    struct DrainWork {
        std::size_t sort_comparisons = 0;
        // Event object bytes plus topic/payload bytes copied into delivery results.
        std::size_t delivered_copy_bytes = 0;
        std::size_t scratch_growths = 0;
        // Records inspected for full replacement accounting, never for an idle drain.
        std::size_t replacement_records = 0;
    };
    // Cumulative saturating work counters; clear/restore do not reset them.
    [[nodiscard]] const DrainWork& drain_work() const noexcept {
        return drain_work_;
    }

    // A subscription added during delivery starts with the next event, in subscription order.
    void subscribe(Handler handler);
    void clear();
    [[nodiscard]] std::size_t pending_count() const noexcept;
    [[nodiscard]] std::vector<SimulationEvent> pending_events() const;
    // Queued events still owed to a handler, in sequence order. An interrupted batch keeps
    // an event whose handlers were all invoked until the batch finishes; it is complete here.
    [[nodiscard]] std::vector<SimulationEvent> undelivered_events() const;
    // Canonical JSON event bytes plus one array separator per queued event of this topic.
    [[nodiscard]] std::size_t pending_bytes(std::string_view topic) const;
    [[nodiscard]] std::uint64_t next_sequence() const noexcept {
        return next_sequence_;
    }
    // Replace queued events after loading; retain subscribers, reset delivery progress.
    void restore_pending(std::vector<SimulationEvent> events, std::uint64_t next_sequence);

private:
    struct PendingEvent {
        SimulationEvent event;
        // A handler that throws has been invoked and must not be invoked again on retry.
        std::size_t next_handler = 0;
        std::optional<std::size_t> handler_count;
    };
    struct DueBuffer {
        explicit DueBuffer(std::vector<PendingEvent>& scratch)
            : retained(scratch) {
            events.swap(retained);
        }
        ~DueBuffer() {
            events.clear();
            if (events.capacity() > retained.capacity()) {
                events.swap(retained);
            }
        }
        // Nested drains borrow independent storage while an outer batch is in flight.
        std::vector<PendingEvent> events;
        std::vector<PendingEvent>& retained;
    };

    static void count_work(std::size_t& counter, std::size_t amount) noexcept {
        counter += std::min(amount, std::numeric_limits<std::size_t>::max() - counter);
    }
    void sort_pending_if_needed();

    template<bool Capture, typename ContinueDelivery>
    std::vector<SimulationEvent> drain_impl(std::uint64_t inclusive_tick,
                                            const ContinueDelivery& continue_delivery) {
        DueBuffer buffer(due_scratch_);
        std::vector<SimulationEvent> delivered;
        for (;;) {
            const bool resuming = pending_batch_size_ != 0;
            if (!resuming) {
                sort_pending_if_needed();
            }

            auto& due = buffer.events;
            due.clear();
            auto first_future = pending_events_.begin();
            const auto batch_end = resuming ? pending_events_.begin() +
                                                  static_cast<std::ptrdiff_t>(pending_batch_size_)
                                            : pending_events_.end();
            while (first_future != batch_end && first_future->event.tick <= inclusive_tick) {
                ++first_future;
            }
            // Scratch is bounded by the eligible prefix of the queued batch.
            const auto due_count = static_cast<std::size_t>(first_future - pending_events_.begin());
            if (due.capacity() < due_count) {
                due.reserve(due_count);
                count_work(drain_work_.scratch_growths, 1);
            }
            for (auto it = pending_events_.begin(); it != first_future; ++it) {
                const auto& event = it->event;
                const auto bytes = pending_bytes_.find(event.topic);
                bytes->second -= event.canonical_size() + 1;
                if (bytes->second == 0) {
                    pending_bytes_.erase(bytes);
                }
                due.push_back(std::move(*it));
            }
            pending_events_.erase(pending_events_.begin(), first_future);
            if (resuming)
                pending_batch_size_ -= due.size();

            std::size_t current = 0;
            const auto requeue = [&] {
                for (std::size_t i = current; i < due.size(); ++i) {
                    const auto& event = due[i].event;
                    pending_bytes_[event.topic] += event.canonical_size() + 1;
                }
                // Preserve this batch's order and handler cutoffs before forming the next batch.
                pending_events_.insert(
                    pending_events_.begin(),
                    std::make_move_iterator(due.begin() + static_cast<std::ptrdiff_t>(current)),
                    std::make_move_iterator(due.end()));
                pending_batch_size_ += due.size() - current;
                order_dirty_ = true;
            };
            try {
                for (; current < due.size(); ++current) {
                    auto& pending = due[current];
                    if (!pending.handler_count)
                        pending.handler_count = handlers_.size();
                    while (pending.next_handler < pending.handler_count.value_or(0)) {
                        if (!continue_delivery()) {
                            requeue();
                            return delivered;
                        }
                        // std::deque appends keep references to existing handler elements valid.
                        const Handler& handler = handlers_[pending.next_handler];
                        ++pending.next_handler;
                        handler(pending.event);
                    }
                    if constexpr (Capture) {
                        delivered.push_back(pending.event);
                        count_work(drain_work_.delivered_copy_bytes, sizeof(SimulationEvent));
                        count_work(drain_work_.delivered_copy_bytes, pending.event.topic.size());
                        count_work(drain_work_.delivered_copy_bytes, pending.event.payload.size());
                    }
                    // Keep the failed event and suffix charged during callbacks so
                    // reentrant publication cannot take their reserved capacity.
                    if (durable_ && !IsGroundNotification(pending.event.topic)) {
                        --usage_.count;
                        usage_.text_bytes -=
                            pending.event.topic.size() + pending.event.payload.size();
                    }
                }
            } catch (...) {
                requeue();
                throw;
            }

            if (!resuming || pending_batch_size_ != 0)
                return delivered;
        }
    }

    bool durable_ = false;
    PendingEventUsage usage_;
    bool order_dirty_ = false;
    std::vector<PendingEvent> due_scratch_;
    DrainWork drain_work_;
    std::uint64_t next_sequence_ = 0;
    std::vector<PendingEvent> pending_events_;
    // An interrupted batch stays at the front, ahead of callback publications.
    std::size_t pending_batch_size_ = 0;
    std::map<std::string, std::size_t, std::less<>> pending_bytes_;
    std::deque<Handler> handlers_;
};

std::vector<SimulationEvent> make_eventbus_order_fixture();
EventBusReplayResult replay_eventbus_order_fixture();
std::string eventbus_order_checksum(const std::vector<SimulationEvent>& events);
std::vector<std::string> describe_event_order(const std::vector<SimulationEvent>& events);

} // namespace luminumbra::simulation
