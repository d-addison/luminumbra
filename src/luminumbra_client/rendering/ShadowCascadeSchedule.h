#pragma once

// Deterministic per-frame update schedule for the shadow cascades. GL-free.
//
// Each cascade has an interval: it re-renders when frame_index % interval equals
// cascade_index % interval, so interval 1 renders every frame and the far cascades
// rotate through different frames. A skipped cascade keeps its last depth layer AND the
// light-space matrix it was rendered with (the consumer keeps both), so a stale cascade
// is always sampled consistently. A full refresh renders every cascade; it is forced on
// the first plan, after invalidate(), on an interval change, on a resize generation
// change, on a camera jump or snap turn, on sun/moon direction movement beyond a small
// threshold, and on a gap in frame indices.

#include "ShadowMap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <optional>
#include <vector>

namespace Luminumbra::Rendering {

class ShadowCascadeSchedule {
public:
    static constexpr std::size_t kCascadeCount = static_cast<std::size_t>(ShadowMap::CASCADE_COUNT);
    using Intervals = std::array<int, kCascadeCount>;
    using Mask = std::array<bool, kCascadeCount>;

    static constexpr int kMaxInterval = 8;
    // Camera displacement between consecutive planned frames that counts as a teleport.
    static constexpr float kJumpDistanceM = 16.0f;
    // Cosine of the view-direction change between planned frames that counts as a snap turn.
    static constexpr float kSnapTurnCosine = 0.8660254f; // 30 degrees
    // Chord length between unit light directions (about 0.25 degrees).
    static constexpr float kLightDriftChord = 0.004363f;

    struct Inputs {
        std::uint64_t frame_index = 0;
        glm::vec3 camera_position{0.0f};
        glm::vec3 camera_forward{0.0f, 0.0f, -1.0f};
        // Unit direction of the active shadow-casting luminary.
        glm::vec3 light_direction{0.0f, -1.0f, 0.0f};
        // Increments whenever the render targets or projection were rebuilt.
        std::uint64_t resize_generation = 0;
        // Caller-requested full refresh (stills, previews, captures).
        bool force_full_refresh = false;
    };

    static constexpr Intervals kEveryFrame{1, 1, 1, 1};

    static constexpr Intervals Sanitized(const Intervals& requested) noexcept {
        Intervals out = requested;
        for (int& value : out)
            value = std::clamp(value, 1, kMaxInterval);
        return out;
    }

    // Whether a cascade is due on a frame, ignoring forced refreshes.
    static constexpr bool
    Due(const Intervals& intervals, std::size_t cascade, std::uint64_t frame_index) noexcept {
        const auto interval = static_cast<std::uint64_t>(intervals[cascade]);
        return frame_index % interval == static_cast<std::uint64_t>(cascade) % interval;
    }

    // Folds freshly computed light-space matrices into the stored set: only cascades that
    // rendered take the new matrix, so a stale layer keeps the matrix it was rendered with.
    static void MergeMatrices(std::vector<glm::mat4>& stored,
                              const std::vector<glm::mat4>& fresh,
                              const Mask& rendered) {
        const bool all = std::all_of(rendered.begin(), rendered.end(), [](bool r) { return r; });
        if (all || stored.size() < kCascadeCount || fresh.size() < kCascadeCount) {
            stored = fresh;
            return;
        }
        for (std::size_t i = 0; i < kCascadeCount; ++i) {
            if (rendered[i])
                stored[i] = fresh[i];
        }
    }

    // Changing the intervals forces the next plan to refresh every cascade.
    void set_intervals(const Intervals& requested) noexcept {
        const Intervals next = Sanitized(requested);
        if (next != m_intervals) {
            m_intervals = next;
            m_force_pending = true;
        }
    }
    const Intervals& intervals() const noexcept {
        return m_intervals;
    }
    bool amortised() const noexcept {
        return std::any_of(m_intervals.begin(), m_intervals.end(), [](int v) { return v > 1; });
    }

    // Resize, shader reload and resource recreation call this: stale layers are invalid.
    void invalidate() noexcept {
        m_force_pending = true;
    }
    bool refresh_pending() const noexcept {
        return m_force_pending;
    }

    // Returns the cascades to render this frame. Planning the same frame index again
    // (parity captures, far-world replay) returns the same mask unless invalidated.
    Mask plan(const Inputs& in) noexcept {
        const bool same_frame = m_plan && m_plan->frame_index == in.frame_index &&
                                !m_force_pending && !in.force_full_refresh;
        if (same_frame)
            return m_plan->mask;

        // Interval-one cascades are always due, so the checks only matter when amortised.
        bool full = true;
        if (amortised() && m_plan && !m_force_pending && !in.force_full_refresh)
            full = RequiresFullRefresh(in);

        Mask mask{};
        for (std::size_t i = 0; i < kCascadeCount; ++i)
            mask[i] = full || Due(m_intervals, i, in.frame_index);

        State next;
        next.frame_index = in.frame_index;
        next.camera_position = in.camera_position;
        next.camera_forward = in.camera_forward;
        next.resize_generation = in.resize_generation;
        next.reference_light = (full || !m_plan) ? in.light_direction : m_plan->reference_light;
        next.mask = mask;
        m_plan = next;
        m_force_pending = false;
        return mask;
    }

private:
    struct State {
        std::uint64_t frame_index = 0;
        glm::vec3 camera_position{0.0f};
        glm::vec3 camera_forward{0.0f, 0.0f, -1.0f};
        glm::vec3 reference_light{0.0f, -1.0f, 0.0f};
        std::uint64_t resize_generation = 0;
        Mask mask{};
    };

    static bool Finite(const glm::vec3& v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    bool RequiresFullRefresh(const Inputs& in) const noexcept {
        const State& prev = *m_plan;
        if (!Finite(in.camera_position) || !Finite(in.camera_forward) ||
            !Finite(in.light_direction))
            return true;
        // Time moved backwards or any frame was skipped: a cascade due on a skipped frame
        // would otherwise wait for its next due frame and stay stale past its interval.
        if (in.frame_index != prev.frame_index + 1u)
            return true;
        if (in.resize_generation != prev.resize_generation)
            return true;
        if (glm::distance(in.camera_position, prev.camera_position) > kJumpDistanceM)
            return true;
        if (glm::dot(in.camera_forward, prev.camera_forward) < kSnapTurnCosine)
            return true;
        return glm::distance(in.light_direction, prev.reference_light) > kLightDriftChord;
    }

    Intervals m_intervals = kEveryFrame;
    bool m_force_pending = true;
    std::optional<State> m_plan;
};

} // namespace Luminumbra::Rendering
