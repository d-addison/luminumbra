#pragma once

// CPU animation core.
//
// Skeleton/Clip/Pose structs plus pure sampling/blending functions driven from
// the 30 Hz fixed simulation tick (pose sampling is FIRST in the tick order,
// the deterministic runtime contract ). All math is explicit scalar float math — no SIMD
// intrinsics, no fast-math dependence; AnimationRuntime.cpp is compiled with
// -ffp-contract=off so debug and release produce bit-identical poses (the
// pose-determinism gate asserts a committed checksum in both presets).

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "entt/entity/registry.hpp"

#include "SkinnedMeshFormat.h"

namespace luminumbra::ai {
class TickAdmission;
}

namespace luminumbra::animation {

struct JointPose {
    float translation[3] = {0.0f, 0.0f, 0.0f};
    float rotation[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w (unit quaternion)
    float scale[3] = {1.0f, 1.0f, 1.0f};
};

struct Pose {
    std::vector<JointPose> joints;
    MorphWeights morphWeights{};
};

struct SkeletonJoint {
    uint32_t nameHash = 0;
    int32_t parentIndex = -1; // must precede this joint in the array
    float inverseBind[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    JointPose bindPose;
};

struct Skeleton {
    std::vector<SkeletonJoint> joints;
    MorphBinding morph{};
};

struct ClipTrack {
    uint32_t jointNameHash = 0;
    AnimTargetType targetType = AnimTargetType::Translation;
    uint32_t componentCount = 0; // 3 for T/S, 4 for R, target count for weights
    AnimInterpolation interpolation = AnimInterpolation::LegacyLinear;
    std::vector<float> times;  // ascending keyframe times (seconds)
    std::vector<float> values; // keyCount * componentCount; cubic uses triples
    int32_t jointIndex = -1;   // optional cache for a clip bound to a known skeleton
};

struct AnimationClip {
    float duration = 0.0f;
    std::vector<ClipTrack> tracks;
};

// Conversions from the on-disk LMS2/.lanim assets.
Skeleton BuildSkeleton(const SkinnedMeshAsset& asset);
AnimationClip BuildClip(const AnimClipAsset& asset);
// Resolve track names once for frequently sampled visual clips.
void BindClip(const Skeleton& skeleton, AnimationClip& clip);

// Pure: the skeleton's bind-local pose.
Pose MakeBindPose(const Skeleton& skeleton);

// Pure: samples the clip at time t (seconds, clamped to [0, duration]).
// Joints without a track keep their bind-local pose. Keyframes interpolate
// according to their interpolation mode. Legacy clips retain quaternion nlerp.
Pose SamplePose(const Skeleton& skeleton, const AnimationClip& clip, float time);
void SamplePoseInto(const Skeleton& skeleton, const AnimationClip& clip, float time, Pose& pose);

// Pure: per-joint blend of two same-size poses. alpha = 0 returns a,
// alpha = 1 returns b. Translations/scales lerp, rotations nlerp.
Pose BlendPoses(const Pose& a, const Pose& b, float alpha);
// May reuse either input as output.
void BlendPosesInto(const Pose& a, const Pose& b, float alpha, Pose& out);

// Joint palette for GPU skinning: per joint a column-major 4x4 matrix
// global(joint) * inverseBind(joint), flattened to 16 floats each. Parents
// must precede children in the skeleton joint array.
void ComputeJointPalette(const Skeleton& skeleton,
                         const Pose& pose,
                         std::vector<float>& outPalette);

// Shared scalar primitives behind BlendPoses and ComputeJointPalette. The ordered body pose
// evaluator (BodyPose.h) uses these exact functions, so a layered pose and a legacy blend agree
// bit for bit on the same inputs.
//
// Neighborhood-corrected normalized lerp (shortest arc) of two x, y, z, w quaternions.
void NlerpRotation(const float a[4], const float b[4], float u, float out[4]);
// Column-major model-space matrix of every joint: global(parent) * local. Parents must precede
// children; a joint whose parent index is not lower than its own is treated as a root.
void ComputeGlobalMatrices(const Skeleton& skeleton,
                           const Pose& pose,
                           std::vector<float>& outGlobals);
// Only the path to one socket, without a temporary palette.
bool ComputeJointMatrix(const Skeleton& skeleton, const Pose& pose, size_t joint, float out[16]);

// FNV-1a 64-bit checksum over the exact float bit patterns. Used by the
// pose-determinism gate (identical expectation in debug and release).
uint64_t PoseChecksum(const Pose& pose, uint64_t seed = 14695981039346656037ull);
uint64_t
FloatSpanChecksum(const float* data, size_t count, uint64_t seed = 14695981039346656037ull);

// ECS integration: entities carrying this component get their pose sampled
// and joint palette recomputed every fixed simulation tick.
struct AnimationPlayerComponent {
    const Skeleton* skeleton = nullptr;
    const AnimationClip* clip = nullptr;
    double time = 0.0; // seconds into the clip, advanced by fixed_dt
    bool looping = true;
    Pose pose;                  // sampled local pose (output)
    std::vector<float> palette; // 16 floats per joint (output, GPU skinning)

    // A reloadable model can disappear between posing and rendering. Bind the
    // immutable rig to the component for exactly as long as the renderer reads it.
    std::shared_ptr<const Skeleton> skeleton_owner{};
    void BindSkeleton(std::shared_ptr<const Skeleton> rig) {
        skeleton_owner = std::move(rig);
        skeleton = skeleton_owner.get();
    }
};

// Marks an animation player whose clock and pose belong to the body step. The
// generic tick skips it, so exactly one writer advances and samples it per tick
// (SampleBodyOwnedPose, called from the body step's end-boundary pose).
struct BodyOwnedPoseTag {};

// First system in the deterministic tick order (the deterministic runtime contract ).
// Advances each player's clock by fixed_dt, samples its pose and recomputes
// its joint palette. Players tagged BodyOwnedPoseTag are left to the body step.
void SamplePosesOnTick(entt::registry& registry,
                       double fixed_dt,
                       const ai::TickAdmission* admission = nullptr);

// The single pose writer of a body-owned player: advances its clock by
// fixed_dt, samples the pose, recomputes the palette and returns the pose
// checksum. Returns 0 without writing when the entity has no usable player.
uint64_t SampleBodyOwnedPose(entt::registry& registry, entt::entity entity, double fixed_dt);

// The checksum the pose will have after SampleBodyOwnedPose(fixed_dt), computed
// without writing anything (a refused step must not advance the clock); 0 when
// the entity has no usable player.
uint64_t BodyOwnedPosePreview(const entt::registry& registry, entt::entity entity, double fixed_dt);

// The checksum of a body-owned player's current pose without writing it; 0
// when the entity has no usable player.
uint64_t BodyOwnedPoseChecksum(const entt::registry& registry, entt::entity entity);

} // namespace luminumbra::animation
