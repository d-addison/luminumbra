#include "FieldService.h"

#include <algorithm>
#include <limits>

namespace luminumbra::core {
namespace {
bool valid_grid(std::size_t width, std::size_t height, FieldKernel kernel) {
    return width && height && height <= FieldChannel::MaxCells / width && kernel.valid();
}
} // namespace

FieldChannel::FieldChannel(std::size_t width, std::size_t height, FieldKernel kernel)
    : width_(width)
    , kernel_(kernel) {
    if (!valid_grid(width, height, kernel))
        throw std::invalid_argument("Invalid grid or field kernel");
    cells_.resize(width * height);
    if (kernel.sweeps)
        next_.resize(cells_.size());
}

std::size_t FieldChannel::index(std::size_t x, std::size_t y) const {
    if (x >= width_ || y >= cells_.size() / width_)
        throw std::out_of_range("Field coordinate outside grid");
    return y * width_ + x;
}

std::uint16_t FieldChannel::sample(std::size_t x, std::size_t y) const {
    return cells_[index(x, y)];
}

std::int32_t FieldChannel::adjust(std::size_t x, std::size_t y, std::int32_t delta) {
    auto& cell = cells_[index(x, y)];
    const std::int32_t old = cell;
    const auto applied = std::clamp(delta, -old, std::numeric_limits<std::uint16_t>::max() - old);
    cell = static_cast<std::uint16_t>(old + applied);
    return applied;
}

std::size_t FieldChannel::step() noexcept {
    for (auto& value : cells_)
        value = kernel_.decay(value);
    for (unsigned pass = 0; pass < kernel_.sweeps; ++pass) {
        std::fill(next_.begin(), next_.end(), 0u);
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            const std::uint32_t value = cells_[i];
            if (!value)
                continue;
            const auto out = value >> kernel_.diffusion_shift;
            auto retained = value;
            const auto send = [&](std::size_t target) {
                next_[target] += out;
                retained -= out;
            };
            const auto x = i % width_;
            if (x > 0)
                send(i - 1);
            if (x + 1 < width_)
                send(i + 1);
            if (i >= width_)
                send(i - width_);
            if (i + width_ < cells_.size())
                send(i + width_);
            next_[i] += retained;
        }
        // With divisor d >= neighbour count n, a cell retains
        // (d - n) * (value / d) + value % d. Both parts attain their
        // maximum at UINT16_MAX. Even n full incoming shares fit.
        for (std::size_t i = 0; i < cells_.size(); ++i)
            cells_[i] = static_cast<std::uint16_t>(next_[i]);
    }
    return cells_.size() * (1 + kernel_.sweeps);
}

bool FieldService::register_channel(std::uint32_t id,
                                    std::size_t width,
                                    std::size_t height,
                                    FieldKernel kernel) {
    return channels_.size() < MaxChannels && valid_grid(width, height, kernel) &&
           channels_.try_emplace(id, width, height, kernel).second;
}

std::size_t FieldService::step() noexcept {
    std::size_t work = 0;
    for (auto& [id, channel] : channels_)
        work += channel.step();
    return work;
}
} // namespace luminumbra::core
