#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <stdexcept>
#include <vector>

namespace luminumbra::core {

// Each step first removes loss / 2^decay_shift, then sends a truncated
// 1 / 2^diffusion_shift share to each in-bounds neighbour per sweep.
struct FieldKernel {
    unsigned decay_shift = 0;
    std::uint32_t loss = 0;
    unsigned diffusion_shift = 4;
    unsigned sweeps = 1;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return decay_shift <= 16 && loss <= (1u << decay_shift) && diffusion_shift >= 2 &&
               diffusion_shift <= 16 && sweeps <= 16;
    }

    [[nodiscard]] constexpr std::uint16_t decay(std::uint16_t value) const {
        if (!valid())
            throw std::invalid_argument("Invalid field kernel");
        return static_cast<std::uint16_t>((value * ((1u << decay_shift) - loss)) >> decay_shift);
    }
};

// Dense scratch or a persistent channel. The owner controls cadence and can
// import/export raw row-major cells without exposing padding or scratch state.
class FieldChannel {
public:
    static constexpr std::size_t MaxCells = 1024 * 1024;
    FieldChannel(std::size_t width, std::size_t height, FieldKernel kernel);

    [[nodiscard]] std::span<std::uint16_t> cells() noexcept {
        return cells_;
    }
    [[nodiscard]] std::span<const std::uint16_t> cells() const noexcept {
        return cells_;
    }
    [[nodiscard]] std::uint16_t sample(std::size_t x, std::size_t y) const;
    // Positive sources and negative sinks saturate. Returns the applied change.
    std::int32_t adjust(std::size_t x, std::size_t y, std::int32_t delta);
    // Returns the number of cells processed across decay and diffusion passes.
    std::size_t step() noexcept;

private:
    [[nodiscard]] std::size_t index(std::size_t x, std::size_t y) const;
    std::size_t width_;
    FieldKernel kernel_;
    std::vector<std::uint16_t> cells_;
    std::vector<std::uint32_t> next_;
};

// Host-thread service. Numeric IDs and units are supplied by the host.
// No registrations means no grids, scratch allocations or cell visits.
class FieldService {
public:
    static constexpr std::size_t MaxChannels = 16;
    using Channels = std::map<std::uint32_t, FieldChannel>;

    // Duplicate IDs, bad parameters and capacity refusals leave all grids intact.
    [[nodiscard]] bool
    register_channel(std::uint32_t id, std::size_t width, std::size_t height, FieldKernel kernel);
    [[nodiscard]] FieldChannel& channel(std::uint32_t id) {
        return channels_.at(id);
    }
    [[nodiscard]] const Channels& channels() const noexcept {
        return channels_;
    }
    // Ascending numeric IDs, independent of registration order.
    std::size_t step() noexcept;

private:
    Channels channels_;
};

} // namespace luminumbra::core
