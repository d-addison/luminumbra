#pragma once

#include "RenderHistory.h"
#include "RenderResourceHandles.h"

#include <algorithm>
#include <array>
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
    const auto palettes = 2 * kHistoryPaletteBytes * instance_cap;
    const auto available = std::numeric_limits<std::uint64_t>::max() - palettes;
    // Two output banks, each with RGBA16F color and R32F reversed depth.
    constexpr std::uint64_t output_bytes = 2 * (8 + 4);
    if (output > available / output_bytes || render > (available - output_bytes * output) / 4)
        return std::nullopt;
    return HistoryBudget{4 * render + output_bytes * output, palettes};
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
        return targets <= 5 && texture_bytes <= budget.texture_bytes &&
               palette_bytes <= budget.palette_bytes;
    }
};

// The entity value includes the EnTT version. A replacement mesh (including a
// different joint remap) or skeleton cannot consume the former pose.
struct PalettePose {
    Rhi::GeometryHandle geometry{};
    std::uintptr_t skeleton = 0;
    glm::mat4 model{1};
    glm::vec4 morph{};
};

// Both metadata and palette payload use identical bank/slot addressing. The
// submitted bank remains immutable until the next normal G-buffer completes.
class PaletteHistorySlots {
public:
    struct Slot {
        std::uint32_t entity;
        std::uint32_t joints;
        PalettePose pose;
        std::uint64_t offset;
    };

    void reserve(std::uint32_t cap) {
        for (auto& bank : banks_)
            bank.reserve(cap);
        cap_ = cap;
        clear();
    }

    void clear(HistoryReset reason = HistoryReset::DeviceReset) {
        clock_.reset(reason);
        for (auto& bank : banks_)
            bank.clear();
        write_ = 0;
        replay_.reset();
        pending_.reset();
    }

    void begin() {
        banks_[write_].clear();
        replay_.reset();
        pending_ = clock_.next_write();
    }

    bool publish() {
        if (!pending_)
            return false;
        const auto key = *pending_;
        pending_.reset();
        replay_ = clock_.read(HistoryResource::Motion);
        HistoryWrites planes;
        planes.set(static_cast<std::size_t>(HistoryResource::Motion));
        if (!clock_.publish(key, planes))
            return false;
        write_ ^= 1u;
        return true;
    }

    HistoryState state() const {
        return clock_.state(HistoryResource::Motion);
    }

    HistoryKey next_write() const {
        return clock_.next_write();
    }

    std::optional<HistoryKey> previous(bool frozen) const {
        return frozen ? replay_ : clock_.read(HistoryResource::Motion);
    }

    const Slot* find(std::uint32_t entity,
                     Rhi::GeometryHandle geometry,
                     std::uintptr_t skeleton,
                     std::uint32_t joints,
                     bool frozen) const {
        if (!previous(frozen))
            return nullptr;
        const auto& bank = banks_[frozen ? write_ : 1 - write_];
        for (const auto& slot : bank) {
            if (slot.entity == entity && slot.pose.geometry == geometry &&
                slot.pose.skeleton == skeleton && slot.joints == joints)
                return &slot;
        }
        return nullptr;
    }

    std::optional<std::uint64_t>
    append(std::uint32_t entity, std::span<const float> palette, const PalettePose& pose = {}) {
        if (!pending_)
            begin();
        auto& bank = banks_[write_];
        if (bank.size() >= cap_ || palette.empty() || palette.size() % 16 != 0 ||
            palette.size_bytes() > kHistoryPaletteBytes)
            return std::nullopt;
        const auto offset = kHistoryPaletteBytes * (write_ * cap_ + bank.size());
        bank.push_back({entity, static_cast<std::uint32_t>(palette.size() / 16), pose, offset});
        return offset;
    }

    std::span<const Slot> slots() const {
        const bool completed = !pending_ && clock_.read(HistoryResource::Motion).has_value();
        return banks_[completed ? 1 - write_ : write_];
    }

private:
    RenderHistory clock_{1};
    std::optional<HistoryKey> pending_, replay_;
    std::array<std::vector<Slot>, 2> banks_;
    std::size_t write_ = 0;
    std::uint32_t cap_ = 0;
};

} // namespace Luminumbra::Rendering
