#include "SimulationPendingState.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace Luminumbra::Persistence {
namespace {
using State = SimulationPendingState;
using Usage = luminumbra::simulation::PendingEventUsage;
using Event = luminumbra::simulation::SimulationEvent;
using Deposit = State::Energy::RegionalDeposit;
constexpr std::string_view kEvents = "pending_events:v1:";
constexpr std::string_view kDeposits = "pending_deposits:v1:";
static_assert(128 + Usage::kMaxEvents * 28 + Usage::kMaxTextBytes +
                  State::Energy::kMaxRegionalDeposits * 24 <=
              State::kMaxFileBytes);

void Check(bool ok) {
    if (!ok)
        throw std::invalid_argument("Invalid pending simulation state");
}

void Append(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
}

std::uint64_t Fingerprint(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char byte : bytes) {
        hash ^= static_cast<unsigned char>(byte);
        hash *= 1099511628211ull;
    }
    return hash;
}

struct Reader {
    std::string_view bytes;
    std::uint64_t read(unsigned width) {
        Check(bytes.size() >= width);
        std::uint64_t value = 0;
        for (unsigned i = 0; i < width; ++i)
            value |= std::uint64_t{static_cast<unsigned char>(bytes[i])} << (8 * i);
        bytes.remove_prefix(width);
        return value;
    }
    std::string text(std::size_t& remaining) {
        const auto length = static_cast<std::size_t>(read(4));
        Check(length <= remaining && length <= bytes.size());
        remaining -= length;
        std::string value(bytes.substr(0, length));
        bytes.remove_prefix(length);
        return value;
    }
    void expect(std::string_view tag) {
        Check(bytes.starts_with(tag));
        bytes.remove_prefix(tag.size());
    }
};

auto EventKey(const Event& event) {
    return std::tie(event.tick, event.lane, event.sequence);
}

// Match the signed packed cell key used by EnergyFieldState.
auto DepositKey(const Deposit& value) {
    return std::tuple{value.cx,
                      static_cast<std::uint32_t>(value.cz),
                      value.channel,
                      value.emitter_id,
                      value.amount};
}

void CheckDeposit(const Deposit& value, int channels) {
    Check(value.amount > 0 && value.amount <= std::numeric_limits<std::uint32_t>::max() &&
          State::Energy::ValidRegionalTarget(value.cx, value.cz, value.channel, channels));
}

void CheckEvent(const Event& event, std::uint64_t cursor, std::set<std::uint64_t>& seen) {
    Check(!luminumbra::simulation::IsGroundNotification(event.topic) && event.sequence < cursor &&
          seen.insert(event.sequence).second);
}
} // namespace

SimulationPendingState SimulationPendingState::capture_energy(const Energy* energy) {
    State state;
    if (energy) {
        while (auto value = energy->pending_deposit(state.deposits.size())) {
            Check(state.deposits.size() < Energy::kMaxRegionalDeposits);
            state.channels = energy->channels();
            state.deposits.push_back(*value);
        }
    }
    return state;
}

SimulationPendingState SimulationPendingState::capture(const Bus& bus, const Energy* energy) {
    auto state = capture_energy(energy);
    state.next_sequence = bus.next_sequence();
    state.events = bus.undelivered_events();
    std::erase_if(state.events, [](const auto& event) {
        return luminumbra::simulation::IsGroundNotification(event.topic);
    });
    return state;
}

std::string SimulationPendingState::event_bytes() const {
    Usage usage;
    std::set<std::uint64_t> seen;
    for (const auto& event : events) {
        usage.add(event.topic, event.payload);
        CheckEvent(event, next_sequence, seen);
    }
    auto sorted = events;
    std::ranges::sort(sorted, {}, EventKey);
    std::string bytes(kEvents);
    Append(bytes, next_sequence, 8);
    Append(bytes, sorted.size(), 4);
    for (const auto& event : sorted) {
        Append(bytes, event.tick, 8);
        Append(bytes, static_cast<std::uint32_t>(event.lane), 4);
        Append(bytes, event.sequence, 8);
        Append(bytes, event.topic.size(), 4);
        bytes += event.topic;
        Append(bytes, event.payload.size(), 4);
        bytes += event.payload;
    }
    return bytes;
}

std::string SimulationPendingState::deposit_bytes() const {
    Check(deposits.size() <= Energy::kMaxRegionalDeposits && (!deposits.empty() || channels == 0));
    auto sorted = deposits;
    std::ranges::sort(sorted, {}, DepositKey);
    std::string bytes(kDeposits);
    Append(bytes, static_cast<std::uint32_t>(channels), 4);
    Append(bytes, sorted.size(), 4);
    for (const auto& value : sorted) {
        CheckDeposit(value, channels);
        Append(bytes, static_cast<std::uint32_t>(value.cz), 4);
        Append(bytes, static_cast<std::uint32_t>(value.cx), 4);
        Append(bytes, static_cast<std::uint32_t>(value.channel), 4);
        Append(bytes, value.emitter_id, 8);
        Append(bytes, value.amount, 4);
    }
    return bytes;
}

std::string SimulationPendingState::encode() const {
    std::string bytes = "SPN1";
    Append(bytes, 1, 4);
    bytes += event_bytes();
    bytes += deposit_bytes();
    Append(bytes, Fingerprint(bytes), 8);
    return bytes;
}

bool SimulationPendingState::decode(std::string_view bytes, State& out, std::string& error) {
    try {
        Check(bytes.size() >= 16 && bytes.size() <= kMaxFileBytes);
        Reader input{bytes.substr(0, bytes.size() - 8)};
        Check(Fingerprint(input.bytes) == Reader{bytes.substr(bytes.size() - 8)}.read(8));
        input.expect("SPN1");
        Check(input.read(4) == 1);
        State candidate;
        input.expect(kEvents);
        candidate.next_sequence = input.read(8);
        const auto count = static_cast<std::size_t>(input.read(4));
        Check(count <= Usage::kMaxEvents && count <= input.bytes.size() / 28);
        candidate.events.reserve(count);
        std::size_t remaining = Usage::kMaxTextBytes;
        std::set<std::uint64_t> seen;
        for (std::size_t i = 0; i < count; ++i) {
            Event event;
            event.tick = input.read(8);
            event.lane = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(input.read(4)));
            event.sequence = input.read(8);
            event.topic = input.text(remaining);
            event.payload = input.text(remaining);
            CheckEvent(event, candidate.next_sequence, seen);
            Check(i == 0 || EventKey(candidate.events.back()) < EventKey(event));
            candidate.events.push_back(std::move(event));
        }
        input.expect(kDeposits);
        const auto channels = input.read(4);
        const auto pending = static_cast<std::size_t>(input.read(4));
        Check(channels <= 64 && (pending == 0) == (channels == 0) &&
              pending <= Energy::kMaxRegionalDeposits && input.bytes.size() == pending * 24);
        candidate.channels = static_cast<int>(channels);
        candidate.deposits.reserve(pending);
        for (std::size_t i = 0; i < pending; ++i) {
            Deposit value;
            value.cz = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(input.read(4)));
            value.cx = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(input.read(4)));
            const auto channel = input.read(4);
            Check(channel < channels);
            value.channel = static_cast<int>(channel);
            value.emitter_id = input.read(8);
            value.amount = input.read(4);
            CheckDeposit(value, candidate.channels);
            Check(i == 0 || DepositKey(candidate.deposits.back()) <= DepositKey(value));
            candidate.deposits.push_back(value);
        }
        out = std::move(candidate);
        error.clear();
        return true;
    } catch (const std::exception& failure) {
        error = failure.what();
        return false;
    }
}
} // namespace Luminumbra::Persistence
