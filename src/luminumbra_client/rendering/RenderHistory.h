#pragma once

#include <array>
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
    Ao = AmbientOcclusion,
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
    DeviceReset,
    WorldSwap,
    ResolveChange
};

struct HistoryKey {
    std::uint64_t id;
    std::uint64_t generation;
    std::uint64_t rendered_frame;

    bool operator==(const HistoryKey&) const = default;
};

using HistoryWrites = std::bitset<static_cast<std::size_t>(HistoryResource::Count)>;

struct HistoryState {
    std::optional<HistoryKey> key;
    HistoryReset last_reset = HistoryReset::FirstVisibility;
};

// Screen-space histories depend on both extents and the presentation mode.
// The scalar light meter depends only on continuity of the view and world.
constexpr bool InvalidatesHistory(HistoryResource resource, HistoryReset reason) {
    switch (reason) {
        case HistoryReset::Resize:
        case HistoryReset::RenderScaleChange:
        case HistoryReset::WindowModeChange:
            return resource != HistoryResource::Exposure;
        case HistoryReset::ResolveChange:
            return resource == HistoryResource::Color || resource == HistoryResource::Depth;
        default:
            return true;
    }
}

inline HistoryWrites ResolveWrites() {
    HistoryWrites planes;
    planes.set(static_cast<std::size_t>(HistoryResource::Color));
    planes.set(static_cast<std::size_t>(HistoryResource::Depth));
    return planes;
}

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
        for (std::size_t i = 0; i < states_.size(); ++i) {
            states_[i].key = written.test(i) ? std::optional{key} : std::nullopt;
        }
        return true;
    }

    HistoryState state(HistoryResource resource) const {
        const auto index = static_cast<std::size_t>(resource);
        return index < states_.size() ? states_[index] : HistoryState{};
    }

    std::optional<HistoryKey> read(HistoryResource resource) const {
        return state(resource).key;
    }

    // Cancel pending writes even for a partial reset. Unaffected planes keep
    // their actual publication key, never a key from the new generation.
    void reset(HistoryReset reason) {
        last_reset_ = reason;
        ++completed_.generation;
        for (std::size_t i = 0; i < states_.size(); ++i) {
            if (InvalidatesHistory(static_cast<HistoryResource>(i), reason)) {
                states_[i] = {std::nullopt, reason};
            }
        }
    }

    void reset(HistoryResource resource, HistoryReset reason) {
        const auto index = static_cast<std::size_t>(resource);
        if (index < states_.size()) {
            last_reset_ = reason;
            ++completed_.generation;
            states_[index] = {std::nullopt, reason};
        }
    }

    HistoryReset last_reset(HistoryResource resource) const {
        return state(resource).last_reset;
    }

    HistoryReset last_reset() const {
        return last_reset_;
    }

private:
    HistoryKey completed_;
    std::array<HistoryState, static_cast<std::size_t>(HistoryResource::Count)> states_{};
    HistoryReset last_reset_ = HistoryReset::FirstVisibility;
};

} // namespace Luminumbra::Rendering
