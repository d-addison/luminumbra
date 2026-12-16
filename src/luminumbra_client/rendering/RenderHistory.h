#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Luminumbra::Rendering {

enum class HistoryResource {
    Color,
    Depth,
    Motion,
    AmbientOcclusion,
    Volumetrics,
    Exposure,
    Count
};

enum class HistoryReset {
    FirstVisibility,
    Reuse,
    MeshChange,
    SkeletonChange,
    Teleport,
    CameraCut,
    Resize,
    RenderScaleChange,
    WindowModeChange,
    DeviceReset
};

struct HistoryKey {
    std::uint64_t id;
    std::uint64_t generation;
    std::uint64_t rendered_frame;

    bool operator==(const HistoryKey&) const = default;
};

using HistoryWrites = std::bitset<static_cast<std::size_t>(HistoryResource::Count)>;

// One render-owned history set per stable id. Publish the completed frame atomically
// with exactly the planes it wrote. Simulation updates never advance this clock.
class RenderHistory {
public:
    explicit RenderHistory(std::uint64_t id)
        : completed_{id, 1, 0} {}

    HistoryKey next_write() const {
        return {completed_.id, completed_.generation, completed_.rendered_frame + 1};
    }

    [[nodiscard]] bool publish(HistoryKey key, HistoryWrites written) {
        if (key != next_write()) {
            return false;
        }
        completed_ = key;
        valid_ = written;
        return true;
    }

    std::optional<HistoryKey> read(HistoryResource resource) const {
        const auto index = static_cast<std::size_t>(resource);
        if (index >= valid_.size() || !valid_.test(index)) {
            return std::nullopt;
        }
        return completed_;
    }

    void reset(HistoryReset reason) {
        last_reset_ = reason;
        ++completed_.generation;
        valid_.reset();
    }

    HistoryReset last_reset() const {
        return last_reset_;
    }

private:
    HistoryKey completed_;
    HistoryWrites valid_;
    HistoryReset last_reset_ = HistoryReset::FirstVisibility;
};

} // namespace Luminumbra::Rendering
