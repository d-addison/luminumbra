#pragma once

#include "luminumbra_common/animation/ActionSet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::App {

inline constexpr std::size_t kActionBodyBudget = 10; // owner and nine visitors

struct ActionIdentity {
    std::string_view item;
    std::string_view action;
    std::uint64_t sequence = 0; // increasing per connection, zero means absent
};

enum class ActionStop : std::uint8_t {
    None,
    Cancel,
    Stun,
    Traversal,
    Death,
    CustodyLost
};

// One picture of authoritative playback. All views live only through Pose. A follow-up
// is already admitted by gameplay. It starts only when its sequence becomes current.
struct FigureAction {
    ActionIdentity current;
    float progress = 0;
    bool allowFull = false;
    bool committed = false;
    bool inHand = false;     // draw/stow custody is independent of animation progress
    // One-shot restoration/late-join boundary: discards pending outgoing crossings and
    // suppresses markers through the restored progress even on an unchanged sequence.
    // Set false on subsequent live pictures.
    bool historical = false;
    ActionStop stop = ActionStop::None;
    ActionIdentity accepted;
    // Optional normalized crossing times in authored marker order. Leave empty for
    // clip-relative timing. previousProgress closes the outgoing sequence on a skipped link.
    std::span<const float> eventTimes{};
    float previousProgress = -1;
    const luminumbra::animation::Pose* response = nullptr;
    const luminumbra::animation::Pose* reference = nullptr;
    float responseWeight = 1;
};

struct FigureEvent {
    std::uint64_t sequence = 0;
    luminumbra::animation::ActionMarker marker;
};

struct ActionCurves {
    luminumbra::animation::BodyVec3 camera{};
    std::array<float, luminumbra::animation::kMaxActionPivots> pivotDegrees{};
    std::array<float, luminumbra::animation::kMaxActionPivots> pivotMetres{};
};

struct ActionFrame : ActionCurves {
    const luminumbra::animation::ActionClip* clip = nullptr;
    // Retain the part bindings while a cancelled action returns to rest.
    const luminumbra::animation::ActionClip* curveClip = nullptr;
    float frame = 0;
    bool inHand = false;
    std::array<FigureEvent, 2 * luminumbra::animation::kMaxActionMarkers> events{};
    std::size_t count = 0;
    [[nodiscard]] std::span<const FigureEvent> delivered() const {
        return {events.data(), count};
    }
};

// Fixed-capacity action/marker identifier. ActionSet admits ids of at most
// kMaxActionIdBytes, so an admitted id always fits. Stored inline so identities and
// event schedules survive reloads, hides and visitor budget eviction with zero heap
// allocations and zero ActionSet pins. A longer value is refused (the name is left
// empty, never cut short), because a prefix would match a different, shorter id.
struct CompactActionName {
    std::array<char, luminumbra::animation::kMaxActionIdBytes> bytes{};
    std::uint8_t length = 0;

    bool Assign(std::string_view value) noexcept {
        if (value.size() > bytes.size()) {
            length = 0;
            return false;
        }
        length = static_cast<std::uint8_t>(value.size());
        std::copy_n(value.data(), length, bytes.data());
        return true;
    }
    void Clear() noexcept {
        length = 0;
    }
    [[nodiscard]] std::string_view View() const noexcept {
        return {bytes.data(), length};
    }
    [[nodiscard]] bool Empty() const noexcept {
        return length == 0;
    }
    friend bool operator==(const CompactActionName& a, const CompactActionName& b) noexcept {
        return a.View() == b.View();
    }
};

struct CompactActionIdentity {
    CompactActionName item;
    CompactActionName action;
    std::uint64_t sequence = 0;
    bool full = false;

    void Assign(std::string_view i,
                std::string_view a,
                std::uint64_t seq,
                bool isFull = false) noexcept {
        sequence = seq;
        full = isFull;
        // A refused id makes the whole identity invalid (Valid() is false).
        if (!item.Assign(i) || !action.Assign(a)) {
            Clear();
        }
    }
    void Clear() noexcept {
        item.Clear();
        action.Clear();
        sequence = 0;
        full = false;
    }
    [[nodiscard]] bool Valid() const noexcept {
        return sequence != 0 && !item.Empty() && !action.Empty();
    }
};

struct ScheduledActionMarker {
    std::uint32_t frame = 0;
    luminumbra::animation::ActionEvent kind = luminumbra::animation::ActionEvent::Hit;
    CompactActionName name;
    float time = 0;
    bool delivered = false;
    bool deferred = false; // crossed previously while an earlier contact held the frame

    [[nodiscard]] bool Matches(const luminumbra::animation::ActionMarker& marker) const noexcept {
        return frame == marker.frame && kind == marker.kind && name.View() == marker.name;
    }
};

// The logical clock and event queue follow a body across model reloads, hides and
// visitor budget eviction without pinning any ActionSet generation.
struct ActionCursor {
    CompactActionIdentity currentId;
    CompactActionIdentity queuedId;
    std::uint64_t sequence = 0;
    std::array<ScheduledActionMarker, luminumbra::animation::kMaxActionMarkers> schedule{};
    std::size_t scheduleCount = 0;
    float progress = 0;
    float furthest = 0; // highest progress reached for `sequence` (including while excluded)
    float closing = -1;
    // Exact sequence that ran while excluded from playback/rendering and its highest
    // skipped progress. Suppresses only crossings on that excluded sequence; a fresh
    // sequence arriving on the admission picture delivers all its markers normally.
    std::uint64_t skippedSequence = 0;
    float skippedProgress = 0;
    // Set when hidden without observing incoming actions (standalone Hide).
    bool hidden = false;

    [[nodiscard]] bool HasQueued() const noexcept {
        return queuedId.Valid();
    }
    [[nodiscard]] bool HasUndeliveredSchedule() const noexcept {
        for (std::size_t i = 0; i < scheduleCount; ++i) {
            if (!schedule[i].delivered) {
                return true;
            }
        }
        return false;
    }
    void ClearSchedule() noexcept {
        scheduleCount = 0;
        closing = -1;
    }
    void ClearPendingClosing() noexcept {
        for (std::size_t i = 0; i < scheduleCount; ++i) {
            schedule[i].deferred = false;
        }
        closing = -1;
    }
    // Single restoration/suppression boundary: discards deferred crossings and marks
    // every marker up to `watermark` delivered.
    void SuppressThrough(float watermark) noexcept {
        furthest = std::max(furthest, watermark);
        closing = -1;
        for (std::size_t i = 0; i < scheduleCount; ++i) {
            schedule[i].deferred = false;
            if (schedule[i].time <= furthest) {
                schedule[i].delivered = true;
            }
        }
    }
    // Observe an action picture while excluded from playback buffers (over visitor budget
    // or hidden): preserves compact current/accepted identities and tracks skipped progress
    // for the genuinely excluded sequence without ever falsely evicting an idle body.
    void ObserveExcluded(const FigureAction* input, bool lying) noexcept {
        if (!input || !std::isfinite(input->progress) || lying ||
            (input->stop != ActionStop::None &&
             !(input->stop == ActionStop::Cancel && input->committed))) {
            currentId.Clear();
            queuedId.Clear();
            ClearSchedule();
            skippedSequence = 0;
            skippedProgress = 0;
            hidden = false;
            return;
        }
        if (input->historical) {
            ClearPendingClosing();
            skippedSequence = 0;
            skippedProgress = 0;
            hidden = false;
        }
        const auto& id = input->current;
        if (!id.sequence) {
            currentId.Clear();
            queuedId.Clear();
            ClearSchedule();
            skippedSequence = 0;
            skippedProgress = 0;
            hidden = false;
            return;
        }
        if (id.sequence < sequence) {
            queuedId.Clear();
            return;
        }
        std::string_view item = id.item;
        std::string_view action = id.action;
        if (item.empty() && action.empty()) {
            if (id.sequence == currentId.sequence && currentId.Valid()) {
                item = currentId.item.View();
                action = currentId.action.View();
            } else if (id.sequence == queuedId.sequence && queuedId.Valid()) {
                item = queuedId.item.View();
                action = queuedId.action.View();
            } else {
                queuedId.Clear();
                return;
            }
        } else if (item.empty() || action.empty()) {
            queuedId.Clear();
            return;
        } else if ((id.sequence == currentId.sequence && currentId.Valid() &&
                    (currentId.item.View() != item || currentId.action.View() != action)) ||
                   (id.sequence == queuedId.sequence && queuedId.Valid() &&
                    (queuedId.item.View() != item || queuedId.action.View() != action))) {
            queuedId.Clear();
            return;
        }
        const float clamped = std::clamp(input->progress, 0.0f, 1.0f);
        if (id.sequence != sequence) {
            sequence = id.sequence;
            currentId.Assign(item, action, id.sequence, false);
            queuedId.Clear();
            ClearSchedule();
            progress = clamped;
            furthest = clamped;
            skippedSequence = id.sequence;
            skippedProgress = clamped;
        } else {
            currentId.Assign(item, action, id.sequence, currentId.full);
            progress = clamped;
            furthest = std::max(furthest, clamped);
            skippedSequence = id.sequence;
            skippedProgress = std::max(skippedProgress, furthest);
            SuppressThrough(skippedProgress);
        }
        hidden = false;
        if (!queuedId.Valid() && input->accepted.sequence > sequence &&
            !input->accepted.item.empty() && !input->accepted.action.empty()) {
            queuedId.Assign(
                input->accepted.item, input->accepted.action, input->accepted.sequence, false);
        }
    }
};

struct BoundaryOffsetCarry {
    luminumbra::animation::BodyVec3 direction{}; // unit model-space offset at transition cut
    luminumbra::animation::BodyVec3 omega{};     // angular velocity of direction in model space
    float length = 0;                            // authored offset length at cut
    float lengthRate = 0;                        // radial velocity (0 for rigid bones)
    bool active = false;
};

struct ActionPlayback {
    std::shared_ptr<const luminumbra::animation::ActionSet> generation;
    ActionFrame output;
    ActionCurves previousCurves;
    ActionCurves lastCurves;
    ActionCurves originCurves;
    ActionCurves curveVelocity;
    const luminumbra::animation::ActionClip* previousCurveClip = nullptr;
    const luminumbra::animation::ActionClip* lastCurveClip = nullptr;
    std::uint32_t blendPivots = 0;
    std::array<float, luminumbra::animation::kMaxActionPivots> blendPivotMin{};
    std::array<float, luminumbra::animation::kMaxActionPivots> blendPivotMax{};
    float elapsed = 0;
    float duration = 0;
    float lastStep = 0;
    bool history = false;
    bool heldContact = false;
    luminumbra::animation::Pose sample;
    luminumbra::animation::Pose scratch;
    luminumbra::animation::Pose previous;
    luminumbra::animation::Pose last;
    luminumbra::animation::Pose origin;
    luminumbra::animation::Pose velocity; // rotation.xyz holds the angular velocity vector
    std::vector<luminumbra::animation::BodyQuat> arcs;
    std::vector<BoundaryOffsetCarry> boundaryOffsets;
    std::vector<std::uint8_t> fading;

    void ResetTransient() {
        output.clip = nullptr;
        output.curveClip = nullptr;
        output.frame = 0;
        output.inHand = false;
        output.count = 0;
        static_cast<ActionCurves&>(output) = {};
        previousCurves = {};
        lastCurves = {};
        originCurves = {};
        curveVelocity = {};
        previousCurveClip = nullptr;
        lastCurveClip = nullptr;
        blendPivots = 0;
        blendPivotMin.fill(0.0f);
        blendPivotMax.fill(0.0f);
        elapsed = 0;
        duration = 0;
        lastStep = 0;
        history = false;
        heldContact = false;
        std::fill(fading.begin(), fading.end(), std::uint8_t{0});
    }
};

} // namespace Luminumbra::Client::App
