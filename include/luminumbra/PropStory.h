#pragma once

#include <cstdint>
#include <stdexcept>

namespace Luminumbra::Props {

// Linear UNORM8 channels. Only the retained base belongs in a root record.
struct StoryState {
    static constexpr std::uint8_t decay = 1;
    static constexpr std::uint8_t repaired = 2;

    std::uint8_t age{}, neglect{}, burn{}, flood_line{}, damage{}, flags{};
    std::uint16_t reserved{};

    [[nodiscard]] static constexpr std::uint8_t Quantize(float value) {
        if (!(value >= 0 && value <= 1)) {
            throw std::invalid_argument("Prop story channel outside the unit interval");
        }
        return static_cast<std::uint8_t>(value * 255.f + .5f);
    }
    [[nodiscard]] constexpr bool Valid() const {
        return (flags & ~(decay | repaired)) == 0 && reserved == 0;
    }
    [[nodiscard]] constexpr float FractureWeight() const {
        return damage / 255.f;
    }
    bool operator==(const StoryState&) const = default;
};
static_assert(sizeof(StoryState) == 8);
static_assert(sizeof(StoryState) * 16384 == 128 * 1024);

// One age step per three simulation minutes and one neglect step per minute
// at 30 Hz. Always sample from placement, including after a rewind or reload.
[[nodiscard]] constexpr StoryState
CosmeticDecay(std::uint64_t placement_tick, std::uint64_t world_tick, StoryState base) {
    if (!(base.flags & StoryState::decay) || world_tick <= placement_tick) {
        return base;
    }
    const auto minutes = (world_tick - placement_tick) / 1800;
    const auto advance = [](std::uint8_t value, std::uint64_t steps) {
        return static_cast<std::uint8_t>(steps >= 255u - value ? 255u : value + steps);
    };
    base.age = advance(base.age, minutes / 3);
    base.neglect = advance(base.neglect, minutes);
    return base;
}

struct StoryPlacement {
    StoryState base{};
    std::uint64_t placement_tick{};

    [[nodiscard]] constexpr StoryState At(std::uint64_t world_tick) const {
        return CosmeticDecay(placement_tick, world_tick, base);
    }
    bool operator==(const StoryPlacement&) const = default;
};

} // namespace Luminumbra::Props
