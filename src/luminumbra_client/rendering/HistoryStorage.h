#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

// Match the float product at startup, including ties at half a render pixel.
inline std::uint32_t HistoryRenderExtent(std::uint32_t extent, float scale) {
    return static_cast<std::uint32_t>(std::llround(static_cast<float>(extent) * scale));
}

inline constexpr std::uint64_t kHistoryPaletteBytes = 256u * 16u * sizeof(float);
static_assert(sizeof(float) == 4);

struct HistoryBudget {
    std::uint64_t texture_bytes;
    std::uint64_t palette_bytes;

    std::uint64_t bytes() const {
        return texture_bytes + palette_bytes;
    }
};

inline std::optional<HistoryBudget> HistoryStorageBound(std::uint32_t width,
                                                        std::uint32_t height,
                                                        float scale,
                                                        std::uint32_t instance_cap) {
    constexpr std::uint32_t max_extent = std::numeric_limits<std::int32_t>::max();
    if (!width || !height || width > max_extent || height > max_extent || !std::isfinite(scale))
        return std::nullopt;
    scale = std::clamp(scale, 0.5f, 1.0f);
    const auto output = std::uint64_t{width} * height;
    const auto render =
        std::uint64_t{HistoryRenderExtent(width, scale)} * HistoryRenderExtent(height, scale);
    const auto palettes = kHistoryPaletteBytes * instance_cap;
    const auto available = std::numeric_limits<std::uint64_t>::max() - palettes;
    if (output > available / 16 || render > (available - 16 * output) / 4)
        return std::nullopt;
    return HistoryBudget{4 * render + 16 * output, palettes};
}

// Live storage and lifetime allocation events are independent. Releasing a temporary
// or redefining a texture with identical dimensions cannot hide steady-state churn.
struct HistoryStorage {
    std::uint64_t texture_bytes = 0;
    std::uint64_t palette_bytes = 0;
    std::uint64_t targets = 0;
    std::uint64_t allocations = 0;

    bool operator==(const HistoryStorage&) const = default;

    void add_target(std::uint64_t bytes) {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        texture_bytes = bytes > maximum - texture_bytes ? maximum : texture_bytes + bytes;
        ++targets;
    }

    bool within(const HistoryBudget& budget) const {
        return targets <= 3 && texture_bytes <= budget.texture_bytes &&
               palette_bytes <= budget.palette_bytes;
    }
};

// A dense prefix describes only the last submission. The cap limits retained poses,
// never the number of draws. Slots are overwritten only after drawing the pose.
class PaletteHistorySlots {
public:
    struct Slot {
        std::uint32_t entity;
        std::uint32_t joints;
    };

    void reserve(std::uint32_t cap) {
        slots_.reserve(cap);
        cap_ = cap;
        clear();
    }

    void clear() {
        slots_.clear();
    }

    std::optional<std::uint64_t> append(std::uint32_t entity, std::span<const float> palette) {
        if (slots_.size() >= cap_ || palette.empty() || palette.size() % 16 != 0 ||
            palette.size_bytes() > kHistoryPaletteBytes)
            return std::nullopt;
        const auto offset = kHistoryPaletteBytes * slots_.size();
        slots_.push_back({entity, static_cast<std::uint32_t>(palette.size() / 16)});
        return offset;
    }

    std::span<const Slot> slots() const {
        return slots_;
    }

private:
    std::vector<Slot> slots_;
    std::uint32_t cap_ = 0;
};

} // namespace Luminumbra::Rendering
