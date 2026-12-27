#pragma once

// The exact bytes of numbers and ground objects in the state of a joinable session.

#include "../world/GroundObjectStore.h"

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::world::SessionBytes {

inline constexpr std::size_t kItemBytes = 58 + Containers::ItemState::kBytes;
// The item record of the saves that came before cells: condition and made tick only.
inline constexpr std::size_t kPreviousItemBytes = 58 + Containers::ItemState::kPreviousBytes;

template<std::unsigned_integral T, typename Output>
void Put(Output& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<typename Output::value_type>((value >> (8 * i)) & 255u));
}

// The caller has checked the size.
template<std::unsigned_integral T, typename Input>
T Get(const Input& in, std::size_t& at) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= std::uint64_t{static_cast<std::uint8_t>(in[at++])} << (8 * i);
    return static_cast<T>(value);
}

// Every field of the state, in this order, whether or not the item is individual: the
// records that hold it are fixed in size.
inline void PutState(std::string& out, const Containers::ItemState& state) {
    Put(out, state.condition);
    Put(out, state.made_tick);
    Put(out, state.tool_serial);
    Put(out, state.cell.serial);
    Put(out, state.cell.charge);
    Put(out, state.cell.progress);
    Put(out, state.cell.damaged);
    Put(out, state.cell.last_turn_plus_one);
}

// The caller has checked the size. The result is not yet checked with `Valid()`.
inline Containers::ItemState GetState(std::string_view in, std::size_t& at) {
    Containers::ItemState state;
    state.condition = Get<std::uint8_t>(in, at);
    state.made_tick = Get<std::uint64_t>(in, at);
    state.tool_serial = Get<std::uint64_t>(in, at);
    state.cell.serial = Get<std::uint64_t>(in, at);
    state.cell.charge = Get<std::uint16_t>(in, at);
    state.cell.progress = Get<std::uint16_t>(in, at);
    state.cell.damaged = Get<std::uint8_t>(in, at);
    state.cell.last_turn_plus_one = Get<std::uint64_t>(in, at);
    return state;
}

// The layout before cells: the same two numbers, and no serial, so no cell.
inline Containers::ItemState GetPreviousState(std::string_view in, std::size_t& at) {
    Containers::ItemState state;
    state.condition = Get<std::uint8_t>(in, at);
    state.made_tick = Get<std::uint64_t>(in, at);
    return state;
}

inline void PutItem(std::string& out, const GroundObject& item) {
    Put(out, item.id);
    Put(out, item.type);
    Put(out, std::bit_cast<std::uint64_t>(item.x_mm));
    Put(out, std::bit_cast<std::uint64_t>(item.y_mm));
    Put(out, std::bit_cast<std::uint64_t>(item.z_mm));
    Put(out, item.spawn_tick);
    Put(out, item.active_age);
    Put(out, item.despawn_after);
    Put(out, item.payload);
    Put(out, item.flags);
    PutState(out, item.state);
}

enum class StateLayout : std::uint8_t {
    Current,
    Previous
};

inline GroundObject
GetItem(std::string_view in, std::size_t& at, StateLayout layout = StateLayout::Current) {
    GroundObject item;
    item.id = Get<std::uint64_t>(in, at);
    item.type = Get<std::uint32_t>(in, at);
    item.x_mm = std::bit_cast<std::int64_t>(Get<std::uint64_t>(in, at));
    item.y_mm = std::bit_cast<std::int64_t>(Get<std::uint64_t>(in, at));
    item.z_mm = std::bit_cast<std::int64_t>(Get<std::uint64_t>(in, at));
    item.spawn_tick = Get<std::uint64_t>(in, at);
    item.active_age = Get<std::uint32_t>(in, at);
    item.despawn_after = Get<std::uint32_t>(in, at);
    item.payload = Get<std::uint32_t>(in, at);
    item.flags = Get<std::uint16_t>(in, at);
    item.state = layout == StateLayout::Current ? GetState(in, at) : GetPreviousState(in, at);
    return item;
}

} // namespace Luminumbra::world::SessionBytes
