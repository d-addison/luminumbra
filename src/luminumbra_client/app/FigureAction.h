#pragma once

#include "luminumbra_common/animation/ActionSet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::App {

inline constexpr std::size_t kActionBodyBudget = 10; // owner and nine visitors

struct ActionIdentity {
    std::string_view item;
    std::string_view action;
    std::uint64_t sequence = 0; // increasing per body, zero means absent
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
    bool inHand = false; // draw/stow custody is independent of animation progress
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

struct ActionFrame {
    const luminumbra::animation::ActionClip* clip = nullptr;
    float frame = 0;
    bool inHand = false;
    luminumbra::animation::BodyVec3 camera{};
    std::array<float, luminumbra::animation::kMaxActionPivots> pivotDegrees{};
    std::array<FigureEvent, 2 * luminumbra::animation::kMaxActionMarkers> events{};
    std::size_t count = 0;
    [[nodiscard]] std::span<const FigureEvent> delivered() const {
        return {events.data(), count};
    }
};

// Reserved once at model binding. All clip pointers refer to the immutable figure's set.
struct ActionPlayback {
    ActionFrame output;
    const luminumbra::animation::ActionClip* queued = nullptr;
    std::uint64_t queuedSequence = 0;
    std::uint64_t sequence = 0;
    std::size_t delivered = 0;
    std::array<float, luminumbra::animation::kMaxActionMarkers> times{};
    float progress = 0;
    float elapsed = 0;
    float duration = 0;
    float lastStep = 0;
    bool history = false;
    luminumbra::animation::Pose sample;
    luminumbra::animation::Pose scratch;
    luminumbra::animation::Pose previous;
    luminumbra::animation::Pose last;
    luminumbra::animation::Pose origin;
    luminumbra::animation::Pose velocity; // rotation.xyz holds the angular velocity vector
    std::vector<luminumbra::animation::BodyQuat> arcs;
    std::vector<std::uint8_t> fading;
};

} // namespace Luminumbra::Client::App
