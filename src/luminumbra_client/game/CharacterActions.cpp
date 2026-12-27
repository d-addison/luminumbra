#include "game/CharacterModels.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::Client {
namespace {

namespace anim = luminumbra::animation;
using App::ActionCursor;
using App::ActionCurves;
using App::ActionPlayback;
using App::ActionStop;
using App::FigureAction;

constexpr std::array<float, 3> kCameraLimit{2.0f, 2.0f, 1.5f};

template<std::size_t N>
float SampleCurve(const std::vector<std::array<float, N>>& keys, float frame, std::size_t axis) {
    if (keys.empty()) {
        return 0;
    }
    const auto next = std::ranges::lower_bound(keys, frame, {}, [](const auto& k) { return k[0]; });
    if (next == keys.begin()) {
        return keys.front()[axis];
    }
    if (next == keys.end()) {
        return keys.back()[axis];
    }
    const auto& a = *(next - 1);
    const auto& b = *next;
    return std::lerp(a[axis], b[axis], (frame - a[0]) / (b[0] - a[0]));
}

bool Scheduled(const FigureAction& input, const anim::ActionClip& clip) {
    if (input.eventTimes.empty() || input.eventTimes.size() != clip.markers.size()) {
        return false;
    }
    for (std::size_t i = 0; i < input.eventTimes.size(); ++i) {
        const float t = input.eventTimes[i];
        if (!(t >= 0 && t <= 1)) {
            return false;
        }
        if (i > 0 && (t < input.eventTimes[i - 1] ||
                      ((t == input.eventTimes[i - 1]) !=
                       (clip.markers[i].frame == clip.markers[i - 1].frame)))) {
            return false;
        }
    }
    return true;
}

// A retimed release still reaches the authored pose on its caller's hit frame.
float ScheduledFrame(const ActionCursor& state, const anim::ActionClip& clip) {
    if (clip.markers.empty() || state.scheduleCount != clip.markers.size()) {
        return clip.Frame(state.progress);
    }
    float start = 0;
    float frame = static_cast<float>(clip.first);
    for (std::size_t i = 0; i < clip.markers.size(); ++i) {
        const auto next = static_cast<float>(clip.markers[i].frame);
        const float markerTime = state.schedule[i].time;
        if (state.progress == markerTime) {
            return next;
        }
        if (state.progress < markerTime) {
            return std::lerp(frame, next, (state.progress - start) / (markerTime - start));
        }
        start = markerTime;
        frame = next;
    }
    return std::lerp(frame, static_cast<float>(clip.last), (state.progress - start) / (1 - start));
}

// Rebuild the cursor's inline event schedule for `clip`, remapping delivered and deferred
// flags by marker identity across edited reloads and suppressing newly inserted earlier markers.
void SyncSchedule(ActionCursor& cursor,
                  const anim::ActionClip& clip,
                  const FigureAction& input,
                  bool sameSequence) {
    const bool scheduled = Scheduled(input, clip);
    std::array<App::ScheduledActionMarker, anim::kMaxActionMarkers> next{};
    const std::size_t count = clip.markers.size();
    for (std::size_t i = 0; i < count; ++i) {
        const auto& marker = clip.markers[i];
        auto& dst = next[i];
        dst.frame = marker.frame;
        dst.kind = marker.kind;
        dst.name.Assign(marker.name);
        dst.time = scheduled ? input.eventTimes[i] : clip.Progress(marker.frame);
        dst.delivered = false;
        dst.deferred = false;
        if (sameSequence) {
            bool matched = false;
            for (std::size_t j = 0; j < cursor.scheduleCount; ++j) {
                if (cursor.schedule[j].Matches(marker)) {
                    dst.delivered = cursor.schedule[j].delivered;
                    dst.deferred = cursor.schedule[j].deferred;
                    matched = true;
                    break;
                }
            }
            if (!matched && dst.time <= cursor.furthest) {
                dst.delivered = true;
            }
        }
    }
    cursor.schedule = next;
    cursor.scheduleCount = count;
}

// Stop at the first crossed contact, including every event on that frame. A later
// contact (even on a linked action) gets its own picture. These are visual cues only.
bool DeliverSchedule(ActionCursor& cursor, float through, App::ActionFrame& output) {
    bool contact = false;
    bool hasDeferred = false;
    for (std::size_t i = 0; i < cursor.scheduleCount; ++i) {
        auto& entry = cursor.schedule[i];
        if (entry.delivered) {
            continue;
        }
        if (!entry.deferred && entry.time > through) {
            continue;
        }
        if (contact && static_cast<float>(entry.frame) != output.frame) {
            entry.deferred = true;
            hasDeferred = true;
            continue;
        }
        if (entry.kind == anim::ActionEvent::Hit) {
            contact = true;
            output.frame = static_cast<float>(entry.frame);
        }
        if (output.count < output.events.size()) {
            auto& event = output.events[output.count++];
            event.sequence = cursor.sequence;
            event.marker.frame = entry.frame;
            event.marker.kind = entry.kind;
            event.marker.name.assign(entry.name.View());
        }
        entry.delivered = true;
        entry.deferred = false;
    }
    cursor.closing = hasDeferred ? std::max(cursor.closing, through) : -1.0f;
    return contact;
}

const anim::ActionClip* Select(anim::ActionStyle style,
                               const App::FigureMotion& motion,
                               ActionPlayback& state,
                               ActionCursor& cursor,
                               bool& contact,
                               bool& retimedContact) {
    const auto& set = *state.generation;
    const auto* input = motion.action;
    auto& output = state.output;
    output.count = 0;
    output.inHand = input ? input->inHand : motion.holding;
    const bool outgoingSkipped =
        cursor.hidden || (cursor.sequence != 0 && cursor.skippedSequence == cursor.sequence);

    if (!input && !motion.lying && !outgoingSkipped && cursor.currentId.Valid() &&
        cursor.closing >= 0) {
        const auto* outgoing =
            set.Find(cursor.currentId.item.View(),
                     cursor.currentId.action.View(),
                     style,
                     cursor.currentId.full && CanPlantAction(motion.speed, false, true));
        const float close = cursor.closing;
        cursor.closing = -1;
        if (DeliverSchedule(cursor, close, output) && outgoing) {
            output.frame = std::clamp(output.frame,
                                      static_cast<float>(outgoing->first),
                                      static_cast<float>(outgoing->last));
            contact = true;
            retimedContact = true;
            return outgoing;
        }
        if (cursor.closing < 0) {
            cursor.currentId.Clear();
            cursor.queuedId.Clear();
            cursor.ClearSchedule();
        }
        return nullptr;
    }
    if (!input || !std::isfinite(input->progress) || motion.lying ||
        (input->stop != ActionStop::None &&
         !(input->stop == ActionStop::Cancel && input->committed))) {
        if (input && input->stop == ActionStop::CustodyLost) {
            output.inHand = false;
        }
        cursor.currentId.Clear();
        cursor.queuedId.Clear();
        cursor.ClearSchedule();
        cursor.skippedSequence = 0;
        cursor.skippedProgress = 0;
        cursor.hidden = false;
        return nullptr;
    }
    const auto& id = input->current;
    const bool full = CanPlantAction(motion.speed, motion.lying, input->allowFull);

    // One-shot restoration boundary: handled before closing delivery so no old effect
    // or pending crossing from before restoration may play.
    if (input->historical) {
        cursor.ClearPendingClosing();
        cursor.skippedSequence = 0;
        cursor.skippedProgress = 0;
        cursor.hidden = false;
        if (!id.sequence) {
            cursor.currentId.Clear();
            cursor.queuedId.Clear();
            cursor.ClearSchedule();
            return nullptr;
        }
    }

    if (!input->historical && !outgoingSkipped && cursor.currentId.Valid() &&
        (id.sequence > cursor.sequence || !id.sequence)) {
        const float close = std::max(cursor.closing, input->previousProgress);
        if (close >= 0) {
            const auto* outgoing = set.Find(cursor.currentId.item.View(),
                                            cursor.currentId.action.View(),
                                            style,
                                            cursor.currentId.full && full);
            cursor.closing = -1;
            if (DeliverSchedule(cursor, close, output) && outgoing) {
                output.frame = std::clamp(output.frame,
                                          static_cast<float>(outgoing->first),
                                          static_cast<float>(outgoing->last));
                contact = true;
                retimedContact = true;
                return outgoing;
            }
            if (cursor.closing < 0 && !id.sequence) {
                cursor.currentId.Clear();
                cursor.ClearSchedule();
            }
        }
    }
    if (!id.sequence || id.sequence < cursor.sequence) {
        cursor.queuedId.Clear();
        if (!id.sequence) {
            cursor.currentId.Clear();
            cursor.ClearSchedule();
            cursor.skippedSequence = 0;
            cursor.skippedProgress = 0;
            cursor.hidden = false;
        }
        return nullptr;
    }
    const App::CompactActionIdentity* known = nullptr;
    if (id.sequence == cursor.sequence && cursor.currentId.Valid()) {
        known = &cursor.currentId;
    } else if (cursor.queuedId.Valid() && cursor.queuedId.sequence == id.sequence) {
        known = &cursor.queuedId;
    }
    const auto* clip = known && id.item.empty() && id.action.empty()
                           ? set.Find(known->item.View(), known->action.View(), style, full)
                           : set.Find(id.item, id.action, style, full);
    if (!clip ||
        (known && (known->item.View() != clip->item || known->action.View() != clip->action))) {
        cursor.queuedId.Clear();
        return nullptr;
    }
    const bool sameSequence = id.sequence == cursor.sequence;
    const bool skippedThis = cursor.skippedSequence != 0 && cursor.skippedSequence == id.sequence;
    const bool wasHidden = cursor.hidden;
    const float skippedWatermark = cursor.skippedProgress;
    if (!sameSequence) {
        cursor.sequence = id.sequence;
        cursor.furthest = 0;
        cursor.ClearSchedule();
        cursor.queuedId.Clear();
    }
    cursor.skippedSequence = 0;
    cursor.skippedProgress = 0;
    cursor.hidden = false;
    cursor.currentId.Assign(clip->item, clip->action, id.sequence, clip->full);
    if (!cursor.queuedId.Valid() && input->accepted.sequence > cursor.sequence) {
        const auto& next = input->accepted;
        if (const auto* accepted = set.Find(next.item, next.action, style, false)) {
            cursor.queuedId.Assign(accepted->item, accepted->action, next.sequence, false);
        }
    }
    SyncSchedule(cursor, *clip, *input, sameSequence);
    cursor.progress = std::clamp(input->progress, 0.0f, 1.0f);
    const float scheduledFrame = ScheduledFrame(cursor, *clip);
    output.frame = scheduledFrame;
    if (input->historical) {
        cursor.SuppressThrough(std::max(cursor.furthest, cursor.progress));
    } else if (wasHidden && (sameSequence || cursor.progress > 0)) {
        cursor.SuppressThrough(std::max({cursor.furthest, skippedWatermark, cursor.progress}));
    } else if (skippedThis) {
        cursor.SuppressThrough(std::max(cursor.furthest, skippedWatermark));
    }
    cursor.furthest = std::max(cursor.furthest, cursor.progress);
    const float through = std::max(cursor.progress, cursor.closing);
    cursor.closing = -1;
    contact = DeliverSchedule(cursor, through, output);
    retimedContact = contact && std::abs(scheduledFrame - output.frame) > 1e-4f;
    return clip;
}

glm::quat Rotation(const anim::JointPose& pose) {
    const auto& r = pose.rotation;
    return glm::normalize(glm::quat(r[3], r[0], r[1], r[2]));
}

void StoreRotation(anim::JointPose& joint, const glm::quat& q) {
    joint.rotation[0] = q.x;
    joint.rotation[1] = q.y;
    joint.rotation[2] = q.z;
    joint.rotation[3] = q.w;
}

bool CanKeepLocalPose(const anim::JointPose& origin, const anim::JointPose& target) {
    // Blending identical gait offsets can round to an adjacent float. With no velocity
    // and no representable intermediate value, keep the live gait bits on that joint.
    const auto same = [](float a, float b) {
        return a == b || std::nextafter(a, b) == b;
    };
    return std::ranges::equal(origin.translation, target.translation, same) &&
           std::ranges::equal(origin.rotation, target.rotation, same) &&
           std::ranges::equal(origin.scale, target.scale, same);
}

bool ZeroVelocity(const anim::JointPose& v) {
    return v.rotation[0] == 0.0f && v.rotation[1] == 0.0f && v.rotation[2] == 0.0f &&
           v.translation[0] == 0.0f && v.translation[1] == 0.0f && v.translation[2] == 0.0f &&
           v.scale[0] == 0.0f && v.scale[1] == 0.0f && v.scale[2] == 0.0f;
}

// Keep angular velocity in the joint's tangent space, independent of quaternion sign.
// Velocities reuse JointPose: x, y, z hold radians per second and the fourth value is unused.
void CaptureRotation(const glm::quat& before,
                     const glm::quat& last,
                     float step,
                     float (&omega)[4]) {
    const float inverse = step > 0 ? 1.0f / step : 0.0f;
    auto delta = glm::conjugate(before) * last;
    if (delta.w < 0) {
        delta = -delta;
    }
    const glm::vec3 axis(delta.x, delta.y, delta.z);
    const float length = glm::length(axis);
    const float speed = length > 1e-6f ? 2 * std::atan2(length, delta.w) / length : 2;
    for (int c = 0; c < 3; ++c) {
        omega[c] = axis[c] * speed * inverse;
    }
}

void CaptureLinear(const anim::JointPose& before,
                   const anim::JointPose& last,
                   float step,
                   anim::JointPose& velocity) {
    const float inverse = step > 0 ? 1.0f / step : 0.0f;
    for (int c = 0; c < 3; ++c) {
        velocity.translation[c] = (last.translation[c] - before.translation[c]) * inverse;
        velocity.scale[c] = (last.scale[c] - before.scale[c]) * inverse;
    }
}

glm::quat CarryRotation(const glm::quat& origin,
                        const float (&w)[4],
                        float seconds,
                        float weight,
                        anim::BodyQuat& arc,
                        const glm::quat& target) {
    const glm::vec3 omega(w[0], w[1], w[2]);
    const float speed = glm::length(omega);
    auto turn = origin;
    if (speed > 0 && seconds > 0) {
        turn *= glm::angleAxis(speed * seconds, omega / speed);
    }
    // Pick the shortest arc once. As the live target passes a half turn, stay on
    // that branch instead of suddenly blending the other way around the joint.
    auto delta = glm::conjugate(turn) * target;
    if (glm::dot(delta, glm::quat(arc[3], arc[0], arc[1], arc[2])) < 0) {
        delta = -delta;
    }
    arc = {delta.x, delta.y, delta.z, delta.w};
    if (seconds == 0) {
        return origin;
    }
    const glm::vec3 axis(delta.x, delta.y, delta.z);
    const float length = glm::length(axis);
    if (length > 0) {
        turn *= glm::angleAxis(weight * 2 * std::atan2(length, delta.w), axis / length);
    }
    return glm::normalize(turn);
}

void CarryLinear(const anim::JointPose& origin,
                 const anim::JointPose& velocity,
                 float seconds,
                 float weight,
                 anim::JointPose& target) {
    if (seconds == 0) {
        std::copy_n(origin.translation, 3, target.translation);
        std::copy_n(origin.scale, 3, target.scale);
        return;
    }
    for (int c = 0; c < 3; ++c) {
        const float t = origin.translation[c] + velocity.translation[c] * seconds;
        const float s = origin.scale[c] + velocity.scale[c] * seconds;
        target.translation[c] = std::lerp(t, target.translation[c], weight);
        target.scale[c] = std::lerp(s, target.scale[c], weight);
    }
}

glm::vec3 Translation(const anim::JointPose& pose) {
    return {pose.translation[0], pose.translation[1], pose.translation[2]};
}

void StoreTranslation(anim::JointPose& joint, const glm::vec3& t) {
    joint.translation[0] = t.x;
    joint.translation[1] = t.y;
    joint.translation[2] = t.z;
}

void CarryScale(const anim::JointPose& origin,
                const anim::JointPose& velocity,
                float seconds,
                float weight,
                anim::JointPose& target) {
    if (seconds == 0) {
        std::copy_n(origin.scale, 3, target.scale);
        return;
    }
    for (int c = 0; c < 3; ++c) {
        const float s = origin.scale[c] + velocity.scale[c] * seconds;
        target.scale[c] = std::lerp(s, target.scale[c], weight);
    }
}

void CaptureBoundaryOffset(const glm::quat& prevParentRot,
                           const glm::vec3& prevLocal,
                           const glm::quat& lastParentRot,
                           const glm::vec3& lastLocal,
                           float step,
                           App::BoundaryOffsetCarry& carry) {
    carry = {};
    const glm::vec3 lastModel = lastParentRot * lastLocal;
    const float lastLen = glm::length(lastModel);
    if (!(lastLen > 1e-6f)) {
        return;
    }
    const glm::vec3 uLast = lastModel / lastLen;
    carry.direction = {uLast.x, uLast.y, uLast.z};
    carry.length = lastLen;
    carry.active = true;
    if (step > 0.0f) {
        const glm::vec3 prevModel = prevParentRot * prevLocal;
        const float prevLen = glm::length(prevModel);
        if (prevLen > 1e-6f) {
            carry.lengthRate = (lastLen - prevLen) / step;
            const glm::vec3 uPrev = prevModel / prevLen;
            const glm::vec3 cross = glm::cross(uPrev, uLast);
            const float sinAngle = glm::length(cross);
            const float cosAngle = std::clamp(glm::dot(uPrev, uLast), -1.0f, 1.0f);
            if (sinAngle > 1e-6f) {
                const float angle = std::atan2(sinAngle, cosAngle);
                const glm::vec3 omega = (cross / sinAngle) * (angle / step);
                carry.omega = {omega.x, omega.y, omega.z};
            }
        }
    }
}

glm::vec3 CarryBoundaryOffset(const App::BoundaryOffsetCarry& carry,
                              const glm::quat& liveParentRot,
                              const glm::vec3& targetLocal,
                              float seconds,
                              float weight) {
    const glm::vec3 targetModel = liveParentRot * targetLocal;
    const float targetLen = glm::length(targetModel);
    if (!carry.active || !(targetLen > 1e-6f)) {
        return targetLocal;
    }
    const glm::vec3 uOrigin(carry.direction[0], carry.direction[1], carry.direction[2]);
    if (seconds == 0.0f) {
        return glm::conjugate(liveParentRot) * (uOrigin * carry.length);
    }
    glm::vec3 uCarried = uOrigin;
    const glm::vec3 omega(carry.omega[0], carry.omega[1], carry.omega[2]);
    const float speed = glm::length(omega);
    if (speed > 0.0f) {
        uCarried = glm::normalize(glm::angleAxis(speed * seconds, omega / speed) * uOrigin);
    }
    const glm::vec3 uTarget = targetModel / targetLen;
    const glm::vec3 cross = glm::cross(uCarried, uTarget);
    const float sinAngle = glm::length(cross);
    const float cosAngle = std::clamp(glm::dot(uCarried, uTarget), -1.0f, 1.0f);
    glm::vec3 uBlended = uCarried;
    if (sinAngle > 1e-6f) {
        const float angle = std::atan2(sinAngle, cosAngle);
        uBlended = glm::normalize(glm::angleAxis(weight * angle, cross / sinAngle) * uCarried);
    } else if (cosAngle < 0.0f) {
        const glm::vec3 ref = std::abs(uCarried.x) < 0.9f ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);
        const glm::vec3 ortho = glm::normalize(glm::cross(uCarried, ref));
        uBlended =
            glm::normalize(glm::angleAxis(weight * std::numbers::pi_v<float>, ortho) * uCarried);
    }
    const float carriedLen = std::max(0.0f, carry.length + carry.lengthRate * seconds);
    const float blendedLen = std::lerp(carriedLen, targetLen, weight);
    return glm::conjugate(liveParentRot) * (uBlended * blendedLen);
}

void ModelRotations(const anim::Skeleton& skeleton, const anim::Pose& local, anim::Pose& model) {
    for (std::size_t j = 0; j < local.joints.size(); ++j) {
        const auto parent = static_cast<std::size_t>(skeleton.joints[j].parentIndex);
        const glm::quat turn = parent < j
                                   ? Rotation(model.joints[parent]) * Rotation(local.joints[j])
                                   : Rotation(local.joints[j]);
        StoreRotation(model.joints[j], turn);
    }
}

std::optional<std::size_t> FindMatchingPivot(const anim::ActionClip* source,
                                             const anim::ActionClip& target,
                                             const anim::ActionPivot& pivot) {
    if (!source || source->item != target.item) {
        return std::nullopt;
    }
    for (std::size_t k = 0; k < source->pivots.size(); ++k) {
        if (source->pivots[k].id == pivot.id && source->pivots[k].translate == pivot.translate) {
            return k;
        }
    }
    return std::nullopt;
}

float PivotValue(const ActionCurves& curves, std::size_t index, bool translate) {
    return translate ? curves.pivotMetres[index] : curves.pivotDegrees[index];
}

void CaptureCurves(ActionPlayback& state) {
    static_assert(anim::kMaxActionPivots <= 32);
    state.originCurves = {};
    state.curveVelocity = {};
    state.blendPivots = 0;
    state.blendPivotMin.fill(0.0f);
    state.blendPivotMax.fill(0.0f);
    for (std::size_t i = 0; i < state.originCurves.camera.size(); ++i) {
        state.originCurves.camera[i] = state.lastCurves.camera[i];
        state.curveVelocity.camera[i] =
            state.lastStep > 0
                ? (state.lastCurves.camera[i] - state.previousCurves.camera[i]) / state.lastStep
                : 0.0f;
    }
    const auto* targetClip = state.output.curveClip;
    if (!targetClip) {
        return;
    }
    const bool toRest = state.output.clip == nullptr;
    for (std::size_t i = 0; i < targetClip->pivots.size(); ++i) {
        const auto& pivot = targetClip->pivots[i];
        const bool tr = pivot.translate;
        auto& orig = tr ? state.originCurves.pivotMetres[i] : state.originCurves.pivotDegrees[i];
        auto& vel = tr ? state.curveVelocity.pivotMetres[i] : state.curveVelocity.pivotDegrees[i];
        if (const auto lastIdx = FindMatchingPivot(state.lastCurveClip, *targetClip, pivot)) {
            state.blendPivots |= (std::uint32_t{1} << i);
            orig = PivotValue(state.lastCurves, *lastIdx, tr);
            if (state.lastStep > 0) {
                if (const auto prevIdx =
                        FindMatchingPivot(state.previousCurveClip, *targetClip, pivot)) {
                    vel = (orig - PivotValue(state.previousCurves, *prevIdx, tr)) / state.lastStep;
                }
            }
            const auto& outgoingPivot = state.lastCurveClip->pivots[*lastIdx];
            float lo = orig;
            float hi = orig;
            if (!pivot.keys.empty()) {
                lo = std::min(lo, pivot.minValue);
                hi = std::max(hi, pivot.maxValue);
            }
            if (!outgoingPivot.keys.empty()) {
                lo = std::min(lo, outgoingPivot.minValue);
                hi = std::max(hi, outgoingPivot.maxValue);
            }
            if (toRest || (pivot.keys.empty() && outgoingPivot.keys.empty())) {
                lo = std::min(lo, 0.0f);
                hi = std::max(hi, 0.0f);
            }
            state.blendPivotMin[i] = lo;
            state.blendPivotMax[i] = hi;
        }
    }
}

void BlendCurves(ActionPlayback& state, float weight) {
    for (std::size_t i = 0; i < state.output.camera.size(); ++i) {
        const float limit = kCameraLimit[i];
        const float carried =
            std::clamp(state.originCurves.camera[i] + state.curveVelocity.camera[i] * state.elapsed,
                       -limit,
                       limit);
        state.output.camera[i] =
            std::clamp(std::lerp(carried, state.output.camera[i], weight), -limit, limit);
    }
    const auto* targetClip = state.output.curveClip;
    if (!targetClip) {
        return;
    }
    for (std::size_t i = 0; i < targetClip->pivots.size(); ++i) {
        if ((state.blendPivots & (std::uint32_t{1} << i)) == 0) {
            continue;
        }
        const auto& pivot = targetClip->pivots[i];
        const bool tr = pivot.translate;
        auto& target = tr ? state.output.pivotMetres[i] : state.output.pivotDegrees[i];
        const float origin = PivotValue(state.originCurves, i, tr);
        const float vel = PivotValue(state.curveVelocity, i, tr);
        const float lo = std::min(state.blendPivotMin[i], target);
        const float hi = std::max(state.blendPivotMax[i], target);
        const float carried = std::clamp(origin + vel * state.elapsed, lo, hi);
        target = std::clamp(std::lerp(carried, target, weight), lo, hi);
    }
}

void Transition(ActionPlayback& state,
                const ActionCursor& cursor,
                const anim::Skeleton& skeleton,
                const anim::ActionClip* old,
                const anim::ActionClip* outgoingUpper,
                bool changed,
                bool retimedContact,
                float seconds,
                bool planted,
                anim::Pose& out) {
    const auto* clip = state.output.clip;
    const bool discontinuous = state.heldContact;
    const bool releaseLower =
        !planted && std::ranges::any_of(state.fading, [](std::uint8_t f) { return f == 2; });
    const bool reblend = changed || releaseLower;
    if (reblend && state.history) {
        state.elapsed = 0;
        state.duration = 0.08f;
        CaptureCurves(state);
        ModelRotations(skeleton, state.previous, state.sample);
        ModelRotations(skeleton, state.last, state.scratch);
        const auto& upperBody = state.generation->upperBody.weights;
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            const bool incoming = clip && clip->mask.weights[j] > 0;
            const bool upper = (outgoingUpper && outgoingUpper->mask.weights[j] > 0) ||
                               (old && old->full && j < upperBody.size() && upperBody[j] > 0) ||
                               state.fading[j] == 1;
            const bool lower = (old && old->mask.weights[j] > 0) || state.fading[j] == 2;
            if (upper || (incoming && !clip->full)) {
                state.fading[j] = 1;
            } else if (incoming || (lower && planted && !clip)) {
                state.fading[j] = 2;
            } else {
                state.fading[j] = 0;
            }
        }
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            state.boundaryOffsets[j] = {};
            if (!state.fading[j]) {
                continue;
            }
            const auto parent = static_cast<std::size_t>(skeleton.joints[j].parentIndex);
            const bool boundary = !(parent < j && state.fading[parent] != 0);
            state.arcs[j] = {0, 0, 0, 1};
            state.origin.joints[j] = state.last.joints[j];
            CaptureLinear(state.previous.joints[j],
                          state.last.joints[j],
                          state.lastStep,
                          state.velocity.joints[j]);
            if (boundary) {
                // Compensate a non-fading parent (e.g. tilted pelvis returning to gait)
                // in model-space rotation and arc-carried offset direction at authored length.
                StoreRotation(state.origin.joints[j], Rotation(state.scratch.joints[j]));
                CaptureRotation(Rotation(state.sample.joints[j]),
                                Rotation(state.scratch.joints[j]),
                                state.lastStep,
                                state.velocity.joints[j].rotation);
                if (parent < j) {
                    CaptureBoundaryOffset(Rotation(state.sample.joints[parent]),
                                          Translation(state.previous.joints[j]),
                                          Rotation(state.scratch.joints[parent]),
                                          Translation(state.last.joints[j]),
                                          state.lastStep,
                                          state.boundaryOffsets[j]);
                }
            } else {
                CaptureRotation(Rotation(state.previous.joints[j]),
                                Rotation(state.last.joints[j]),
                                state.lastStep,
                                state.velocity.joints[j].rotation);
            }
        }
        if (clip) {
            for (std::size_t i = 0; i < cursor.scheduleCount; ++i) {
                if (!cursor.schedule[i].delivered &&
                    cursor.schedule[i].kind == anim::ActionEvent::Hit &&
                    cursor.schedule[i].time > cursor.progress) {
                    const float remaining = (cursor.schedule[i].time - cursor.progress) *
                                            static_cast<float>(clip->last - clip->first) /
                                            static_cast<float>(clip->rate);
                    state.duration = std::min(state.duration, remaining);
                    break;
                }
            }
        }
    }
    state.elapsed += seconds;
    if (state.elapsed < state.duration) {
        const float u = state.elapsed / state.duration;
        const float weight = u * u * (3 - 2 * u);
        BlendCurves(state, weight);
        const auto root = state.generation->clips.front().root;
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            const auto parent = static_cast<std::size_t>(skeleton.joints[j].parentIndex);
            auto& local = out.joints[j];
            const glm::quat parentRot =
                parent < j ? Rotation(state.sample.joints[parent]) : glm::quat(1, 0, 0, 0);
            if (!state.fading[j]) {
                StoreRotation(state.sample.joints[j], parentRot * Rotation(local));
                continue;
            }
            const bool boundary = !(parent < j && state.fading[parent] != 0);
            if (boundary) {
                const glm::quat targetModel = parentRot * Rotation(local);
                const glm::quat blendedModel = CarryRotation(Rotation(state.origin.joints[j]),
                                                             state.velocity.joints[j].rotation,
                                                             state.elapsed,
                                                             weight,
                                                             state.arcs[j],
                                                             targetModel);
                StoreRotation(state.sample.joints[j], blendedModel);
                StoreRotation(local, glm::normalize(glm::conjugate(parentRot) * blendedModel));
                if (j != root && state.boundaryOffsets[j].active) {
                    StoreTranslation(local,
                                     CarryBoundaryOffset(state.boundaryOffsets[j],
                                                         parentRot,
                                                         Translation(local),
                                                         state.elapsed,
                                                         weight));
                    CarryScale(state.origin.joints[j],
                               state.velocity.joints[j],
                               state.elapsed,
                               weight,
                               local);
                } else {
                    const auto rootTranslation = std::to_array(local.translation);
                    CarryLinear(state.origin.joints[j],
                                state.velocity.joints[j],
                                state.elapsed,
                                weight,
                                local);
                    if (j == root) {
                        std::ranges::copy(rootTranslation, local.translation);
                    }
                }
            } else {
                if (!ZeroVelocity(state.velocity.joints[j]) ||
                    !CanKeepLocalPose(state.origin.joints[j], local)) {
                    const glm::quat blendedLocal = CarryRotation(Rotation(state.origin.joints[j]),
                                                                 state.velocity.joints[j].rotation,
                                                                 state.elapsed,
                                                                 weight,
                                                                 state.arcs[j],
                                                                 Rotation(local));
                    StoreRotation(local, blendedLocal);
                    CarryLinear(state.origin.joints[j],
                                state.velocity.joints[j],
                                state.elapsed,
                                weight,
                                local);
                }
                StoreRotation(state.sample.joints[j], parentRot * Rotation(local));
            }
        }
    } else if (state.duration > 0 || reblend) {
        state.duration = 0;
        std::ranges::fill(state.fading, 0);
    }
    if (!state.duration && !clip) {
        state.output.curveClip = nullptr;
    }
    if (!state.history || discontinuous) {
        state.previous = out;
        state.previousCurves = state.output;
        state.previousCurveClip = state.output.curveClip;
        state.lastStep = 0;
    } else if (seconds > 0) {
        state.previous.joints.swap(state.last.joints);
        state.previous.morphWeights.swap(state.last.morphWeights);
        state.previousCurves = state.lastCurves;
        state.previousCurveClip = state.lastCurveClip;
        state.lastStep = seconds;
    }
    state.last = out;
    state.lastCurves = state.output;
    state.lastCurveClip = state.output.curveClip;
    state.history = true;
    state.heldContact = retimedContact;
}

} // namespace

void CharacterFigure::Prepare(App::FigurePlay& play, anim::Pose& out) const {
    if (play.actions && play.actions->generation != m_actions) {
        play.ResetModel();
    }
    if (!m_actions || !play.actionSlot || play.actions) {
        return;
    }
    play.actions = std::make_unique<ActionPlayback>();
    play.actions->generation = m_actions;
    auto& state = *play.actions;
    const auto count = m_skeleton.joints.size();
    for (auto* pose : {&out,
                       &state.sample,
                       &state.scratch,
                       &state.previous,
                       &state.last,
                       &state.origin,
                       &state.velocity}) {
        pose->joints.resize(count);
    }
    state.fading.resize(count);
    state.arcs.resize(count);
    state.boundaryOffsets.resize(count);
    std::size_t longest = 0;
    for (const auto& clip : m_actions->clips) {
        for (const auto& marker : clip.markers) {
            longest = std::max(longest, marker.name.size());
        }
    }
    if (longest) {
        for (auto& event : state.output.events) {
            event.marker.name.reserve(longest);
        }
    }
}

void CharacterFigure::LayerAction(const App::FigureMotion& motion,
                                  float seconds,
                                  App::FigurePlay& play,
                                  anim::Pose& out) const {
    auto& state = *play.actions;
    auto& cursor = play.cursor;
    const auto* old = state.output.clip;
    const auto sequence = cursor.sequence;
    const auto progress = cursor.progress;
    bool contact = false;
    bool retimedContact = false;
    const auto* clip = Select(m_style, motion, state, cursor, contact, retimedContact);
    auto& output = state.output;
    output.clip = clip;
    static_cast<ActionCurves&>(output) = {};
    bool changed =
        old != clip || cursor.sequence != sequence || (clip && cursor.progress < progress);
    if (clip) {
        anim::SamplePoseInto(
            m_skeleton, *clip->clip, output.frame / static_cast<float>(clip->rate), state.sample);
        anim::ApplyActionLayer(*clip, out, state.sample, out, &state.scratch);
        output.curveClip = clip;
        for (std::size_t i = 0; i < output.camera.size(); ++i) {
            output.camera[i] = SampleCurve(clip->camera, output.frame, i + 1);
        }
        for (std::size_t i = 0; i < clip->pivots.size(); ++i) {
            const auto& pivot = clip->pivots[i];
            auto& value = pivot.translate ? output.pivotMetres[i] : output.pivotDegrees[i];
            value = pivot.Sample(output.frame);
        }
        if (contact) {
            state.duration = 0;
            changed = false;
            std::ranges::fill(state.fading, 0);
        }
    } else {
        output.frame = 0;
    }
    ApplyLookAndResponse(motion, &state, out);
    const auto* outgoingUpper =
        changed && old && old->full ? m_actions->Find(old->item, old->action, m_style, false) : old;
    Transition(state,
               cursor,
               m_skeleton,
               old,
               outgoingUpper,
               changed,
               retimedContact,
               std::max(0.0f, seconds),
               CanPlantAction(motion.speed, motion.lying, true),
               out);
}

} // namespace Luminumbra::Client
