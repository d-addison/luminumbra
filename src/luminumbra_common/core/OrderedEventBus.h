#pragma once

#include "SimulationClock.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace luminumbra::core {

struct ScheduledEvent {
    std::uint64_t tick = 0;
    std::int32_t lane = 0;
    std::uint64_t sequence = 0;
    std::string topic;
    std::string payload;

    static bool separate_budget(std::string_view) noexcept {
        return false;
    }
    [[nodiscard]] std::size_t canonical_size() const noexcept {
        return topic.size() + payload.size();
    }
    bool operator==(const ScheduledEvent&) const = default;
};

struct PendingEventUsage {
    static constexpr std::size_t kMaxEvents = 16384;
    static constexpr std::size_t kMaxTextBytes = 8u * 1024u * 1024u;
    std::size_t count = 0;
    std::size_t text_bytes = 0;

    // Refuse before consuming a sequence or changing either total.
    void add(std::string_view topic, std::string_view payload) {
        if (count >= kMaxEvents || topic.size() > kMaxTextBytes - text_bytes ||
            payload.size() > kMaxTextBytes - text_bytes - topic.size())
            throw std::length_error("Pending simulation event budget exceeded");
        ++count;
        text_bytes += topic.size() + payload.size();
    }
};

// Hosts with an existing record codec provide their own event aggregate and
// separate-budget predicate. All hosts share ordering, cancellation and retry.
template<typename SimulationEvent>
class BasicOrderedEventBus {
    struct PendingEvent;

public:
    explicit BasicOrderedEventBus(bool durable = true)
        : durable_(durable) {}

    // Prepared once at a load boundary. Swapping into a live bus cannot allocate
    // or dispatch callbacks. Ordinary ticks never replace the queue.
    class PreparedBatch {
        friend class BasicOrderedEventBus;
        std::vector<PendingEvent> events;
        std::map<std::string, std::size_t, std::less<>> bytes;
        PendingEventUsage usage;
        std::uint64_t cursor = 0;
    };
    [[nodiscard]] static PreparedBatch prepare_pending(std::vector<SimulationEvent> events,
                                                       std::uint64_t next_sequence,
                                                       bool durable = true) {
        PreparedBatch batch;
        batch.cursor = next_sequence;
        std::set<std::uint64_t> sequences;
        batch.events.reserve(events.size());
        for (auto& event : events) {
            if (durable) {
                if (event.sequence >= next_sequence || !sequences.insert(event.sequence).second)
                    throw std::invalid_argument("Invalid pending simulation event sequence");
                if (!SimulationEvent::separate_budget(event.topic))
                    batch.usage.add(event.topic, event.payload);
            }
            batch.bytes[event.topic] += event.canonical_size() + 1;
            batch.events.push_back({std::move(event), 0, std::nullopt});
        }
        return batch;
    }
    void install_pending(PreparedBatch batch) noexcept {
        count_work(drain_work_.replacement_records, batch.events.size());
        pending_events_.swap(batch.events);
        pending_bytes_.swap(batch.bytes);
        next_sequence_ = batch.cursor;
        usage_ = batch.usage;
        order_dirty_ = true;
        pending_batch_size_ = 0;
    }
    void set_durable(bool enabled) {
        if (durable_ == enabled)
            return;
        PendingEventUsage usage;
        if (enabled) {
            for (const auto& pending : pending_events_) {
                const auto& event = pending.event;
                if (!SimulationEvent::separate_budget(event.topic))
                    usage.add(event.topic, event.payload);
            }
            count_work(drain_work_.replacement_records, pending_events_.size());
        }
        usage_ = usage;
        durable_ = enabled;
    }
    [[nodiscard]] PendingEventUsage pending_usage() const noexcept {
        return usage_;
    }

    using Handler = std::function<void(const SimulationEvent&)>;

    // Throws std::overflow_error without mutation when the sequence cursor is exhausted.
    std::uint64_t
    publish(std::uint64_t tick, std::string topic, std::string payload, std::int32_t lane = 0) {
        if (next_sequence_ == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("Simulation event sequence exhausted");
        auto usage = usage_;
        if (durable_ && !SimulationEvent::separate_budget(topic))
            usage.add(topic, payload);
        const std::uint64_t sequence = next_sequence_;
        pending_events_.push_back({SimulationEvent{
                                       tick,
                                       lane,
                                       sequence,
                                       std::move(topic),
                                       std::move(payload),
                                   },
                                   0,
                                   std::nullopt});
        order_dirty_ = true;
        const auto& event = pending_events_.back().event;
        pending_bytes_[event.topic] += event.canonical_size() + 1;
        usage_ = usage;
        ++next_sequence_;
        return sequence;
    }
    // The sequence is the cancellation handle. No second queue or cursor.
    // Use the executed tick inside a catch-up frame, since the clock has
    // already advanced to the end of that frame.
    [[nodiscard]] std::uint64_t
    schedule_at(std::uint64_t tick, std::string topic, std::string payload, std::int32_t lane = 0) {
        if (SimulationEvent::separate_budget(topic))
            throw std::invalid_argument("Reserved simulation event topic");
        return publish(tick, std::move(topic), std::move(payload), lane);
    }
    [[nodiscard]] std::uint64_t schedule_after(std::uint64_t now,
                                               std::uint64_t delay,
                                               std::string topic,
                                               std::string payload,
                                               std::int32_t lane = 0) {
        if (delay > std::numeric_limits<std::uint64_t>::max() - now)
            throw std::overflow_error("Simulation event tick exhausted");
        return schedule_at(now + delay, std::move(topic), std::move(payload), lane);
    }
    [[nodiscard]] std::uint64_t schedule_after(const SimulationClock& clock,
                                               std::uint64_t delay,
                                               std::string topic,
                                               std::string payload,
                                               std::int32_t lane = 0) {
        return schedule_after(
            clock.tick_count(), delay, std::move(topic), std::move(payload), lane);
    }

    // Cancellation ends at batch admission. A paused or in-flight batch
    // owes its remaining deliveries, including when a handler throws.
    [[nodiscard]] bool cancel(std::uint64_t sequence) {
        const auto first =
            pending_events_.begin() + static_cast<std::ptrdiff_t>(pending_batch_size_);
        const auto it = std::find_if(first, pending_events_.end(), [sequence](const auto& pending) {
            return pending.event.sequence == sequence;
        });
        if (it == pending_events_.end() || SimulationEvent::separate_budget(it->event.topic))
            return false;
        uncharge_bytes(it->event);
        release(it->event);
        pending_events_.erase(it);
        return true;
    }

    // Aborted delivery retains per-event handler progress. A throwing handler counts as invoked;
    // retry resumes with the next handler, then finishes the batch before sorting publications
    // from callbacks into the next batch.
    std::vector<SimulationEvent> drain(std::uint64_t inclusive_tick,
                                       const std::function<bool()>& continue_delivery = {}) {
        if (continue_delivery) {
            return drain(inclusive_tick, [&continue_delivery] { return continue_delivery(); });
        }
        return drain(inclusive_tick, [] { return true; });
    }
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
                               const std::function<bool()>& continue_delivery = {}) {
        if (continue_delivery) {
            drain_without_capture(inclusive_tick,
                                  [&continue_delivery] { return continue_delivery(); });
            return;
        }
        drain_without_capture(inclusive_tick, [] { return true; });
    }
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
    void subscribe(Handler handler) {
        handlers_.push_back(std::move(handler));
    }
    // Evaluate game conditions once at delivery. A false result consumes the
    // event for this subscriber only. Hosts rebind code when restoring state.
    void subscribe_when(std::function<bool(const SimulationEvent&)> condition, Handler handler) {
        if (!condition || !handler)
            throw std::invalid_argument("Missing event condition or handler");
        subscribe([condition = std::move(condition),
                   handler = std::move(handler)](const SimulationEvent& event) {
            if (condition(event))
                handler(event);
        });
    }
    void clear() {
        usage_ = {};
        order_dirty_ = false;
        pending_events_.clear();
        pending_batch_size_ = 0;
        pending_bytes_.clear();
        handlers_.clear();
        next_sequence_ = 0;
    }
    [[nodiscard]] std::size_t pending_count() const noexcept {
        return pending_events_.size();
    }
    [[nodiscard]] std::vector<SimulationEvent> pending_events() const {
        std::vector<SimulationEvent> events;
        for (const auto& pending : pending_events_)
            events.push_back(pending.event);
        std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) {
            return a.sequence < b.sequence;
        });
        return events;
    }
    // Queued events still owed to a handler, in sequence order. An interrupted batch keeps
    // an event whose handlers were all invoked until the batch finishes; it is complete here.
    [[nodiscard]] std::vector<SimulationEvent> undelivered_events() const {
        std::vector<SimulationEvent> events;
        for (const auto& pending : pending_events_) {
            if (!pending.handler_count || pending.next_handler < *pending.handler_count)
                events.push_back(pending.event);
        }
        std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) {
            return a.sequence < b.sequence;
        });
        return events;
    }
    // Record bytes plus one separator per queued event of this topic.
    [[nodiscard]] std::size_t pending_bytes(std::string_view topic) const {
        const auto found = pending_bytes_.find(topic);
        return found == pending_bytes_.end() ? 0 : found->second;
    }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept {
        return next_sequence_;
    }
    struct Snapshot {
        std::vector<SimulationEvent> events;
        std::uint64_t next_sequence = 0;
    };
    // Stable tick boundaries only. Callback progress is process-local.
    [[nodiscard]] Snapshot snapshot() const {
        if (draining_ || pending_batch_size_)
            throw std::logic_error("Event delivery in progress");
        return {pending_events(), next_sequence_};
    }
    void restore(Snapshot state) {
        if (draining_ || pending_batch_size_)
            throw std::logic_error("Event delivery in progress");
        auto batch = prepare_pending(std::move(state.events), state.next_sequence);
        if (!durable_)
            batch.usage = {};
        install_pending(std::move(batch));
    }

    // Replace queued events after loading; retain subscribers, reset delivery progress.
    void restore_pending(std::vector<SimulationEvent> events, std::uint64_t next_sequence) {
        install_pending(prepare_pending(std::move(events), next_sequence, durable_));
    }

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
    void sort_pending_if_needed() {
        if (!order_dirty_) {
            return;
        }
        std::stable_sort(pending_events_.begin(),
                         pending_events_.end(),
                         [this](const auto& lhs, const auto& rhs) {
                             count_work(drain_work_.sort_comparisons, 1);
                             if (lhs.event.tick != rhs.event.tick) {
                                 return lhs.event.tick < rhs.event.tick;
                             }
                             if (lhs.event.lane != rhs.event.lane) {
                                 return lhs.event.lane < rhs.event.lane;
                             }
                             return lhs.event.sequence < rhs.event.sequence;
                         });
        order_dirty_ = false;
    }

    template<bool Capture, typename ContinueDelivery>
    std::vector<SimulationEvent> drain_impl(std::uint64_t inclusive_tick,
                                            const ContinueDelivery& continue_delivery) {
        struct DeliveryScope {
            bool& draining;
            bool previous;
            ~DeliveryScope() {
                draining = previous;
            }
        } scope{draining_, draining_};
        draining_ = true;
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
                uncharge_bytes(event);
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
                    release(pending.event);
                }
            } catch (...) {
                requeue();
                throw;
            }

            if (!resuming || pending_batch_size_ != 0)
                return delivered;
        }
    }

    void uncharge_bytes(const SimulationEvent& event) {
        const auto bytes = pending_bytes_.find(event.topic);
        bytes->second -= event.canonical_size() + 1;
        if (bytes->second == 0) {
            pending_bytes_.erase(bytes);
        }
    }
    void release(const SimulationEvent& event) {
        if (durable_ && !SimulationEvent::separate_budget(event.topic)) {
            --usage_.count;
            usage_.text_bytes -= event.topic.size() + event.payload.size();
        }
    }

    bool draining_ = false;
    bool durable_;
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

using OrderedEventBus = BasicOrderedEventBus<ScheduledEvent>;

} // namespace luminumbra::core
