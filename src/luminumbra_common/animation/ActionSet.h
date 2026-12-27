#pragma once

#include "BodyPose.h"
#include "RigCompanion.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::animation {

inline constexpr size_t kMaxActionMarkers = 32;
// Longest item, action, marker, pivot or clip identifier admitted by ActionSet.
inline constexpr size_t kMaxActionIdBytes = 32;
inline constexpr size_t kMaxActionPivots = 32;
inline constexpr double kMinActionModelScale = 0.1;
inline constexpr float kMaxActionModelScale = 10;

enum class ActionStyle : uint8_t {
    Realistic,
    Animated
};
enum class ActionEvent : uint8_t {
    Hit,
    Link,
    Sound,
    Flame
};

struct ActionMarker {
    uint32_t frame = 0;
    ActionEvent kind = ActionEvent::Hit;
    std::string name{};
    friend bool operator==(const ActionMarker&, const ActionMarker&) = default;
};

struct ActionSocket {
    std::string id;
    size_t joint = 0;
    BodyVec3 offset{};
    BodyQuat rotation{0, 0, 0, 1};
    friend bool operator==(const ActionSocket&, const ActionSocket&) = default;
};

struct ActionPivot {
    std::string id;
    int parent = -1; // earlier pivot, or item space
    BodyVec3 point{};
    BodyVec3 axis{};
    bool translate = false;
    std::vector<std::array<float, 2>> keys; // frame, degrees or metres
    float minValue = 0;                     // cached authored key minimum
    float maxValue = 0;                     // cached authored key maximum
    [[nodiscard]] float Sample(float frame) const;
    friend bool operator==(const ActionPivot&, const ActionPivot&) = default;
};

struct ActionTip {
    BodyVec3 point{}; // metres relative to the grip, before articulation
    int pivot = -1;
    friend bool operator==(const ActionTip&, const ActionTip&) = default;
};

struct ActionClip {
    std::string item;
    std::string action;
    ActionStyle style = ActionStyle::Realistic;
    bool full = false;
    std::string name;
    std::shared_ptr<const AnimationClip> clip;
    uint32_t rate = 0;
    uint32_t first = 0;
    uint32_t last = 0;
    BodyMask mask;
    size_t root = 0;
    ActionSocket grip;
    ActionSocket contact;
    std::optional<ActionTip> tip;
    std::vector<ActionMarker> markers;
    std::vector<ActionPivot> pivots;
    std::vector<std::array<float, 4>> camera; // frame, pitch, yaw, roll in degrees
    float stiffness = 0;
    float damping = 0;
    float limitMetres = 0;

    [[nodiscard]] float Frame(float progress) const {
        return static_cast<float>(first) + progress * static_cast<float>(last - first);
    }
    [[nodiscard]] float Progress(uint32_t frame) const {
        return static_cast<float>(frame - first) / static_cast<float>(last - first);
    }
};

// Keep root displacement and weighted overrides identical in playback and admission.
bool ApplyActionLayer(
    const ActionClip& row, const Pose& base, Pose& sample, Pose& out, Pose* scratch = nullptr);

struct ActionSet {
    std::string manifestSha256;
    std::vector<ActionClip> clips;
    BodyMask upperBody; // every bound/unmapped joint outside root and support chains
    [[nodiscard]] const ActionClip*
    Find(std::string_view item, std::string_view action, ActionStyle style, bool full) const;
};

struct NamedActionSource {
    std::string name;
    const AnimClipAsset* asset = nullptr;
};

// Only the importer reads unpinned source (empty manifest digest). Published sets must
// name the exact generation, which pins the rig, skeleton and every referenced clip.
ActionSet ReadActionSet(std::string_view text,
                        std::string_view manifestSha256,
                        const body::RigCompanion& rig,
                        const Skeleton& skeleton,
                        std::span<const NamedActionSource> sources);

} // namespace luminumbra::animation
