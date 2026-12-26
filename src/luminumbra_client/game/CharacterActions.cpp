#include "game/CharacterModels.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory>
#include <vector>

namespace Luminumbra::Client {
namespace {

namespace anim = luminumbra::animation;
using App::ActionCursor;
using App::ActionCurves;
using App::ActionPlayback;
using App::ActionStop;
using App::FigureAction;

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
    if (clip.markers.empty()) {
        return clip.Frame(state.progress);
    }
    float start = 0;
    float frame = static_cast<float>(clip.first);
    for (std::size_t i = 0; i < clip.markers.size(); ++i) {
        const auto next = static_cast<float>(clip.markers[i].frame);
        if (state.progress == state.times[i]) {
            return next;
        }
        if (state.progress < state.times[i]) {
            return std::lerp(frame, next, (state.progress - start) / (state.times[i] - start));
        }
        start = state.times[i];
        frame = next;
    }
    return std::lerp(frame, static_cast<float>(clip.last), (state.progress - start) / (1 - start));
}

// Stop at the first crossed contact, including every event on that frame. A later
// contact (even on a linked action) gets its own picture. These are visual cues only.
bool Deliver(ActionCursor& cursor,
             const anim::ActionClip& clip,
             float progress,
             App::ActionFrame& output) {
    bool contact = false;
    while (cursor.delivered < clip.markers.size() && cursor.times[cursor.delivered] <= progress) {
        const auto& marker = clip.markers[cursor.delivered];
        if (contact && static_cast<float>(marker.frame) != output.frame) {
            cursor.closing = progress;
            break;
        }
        if (marker.kind == anim::ActionEvent::Hit) {
            contact = true;
            output.frame = static_cast<float>(marker.frame);
        }
        auto& event = output.events[output.count++];
        event.sequence = cursor.sequence;
        event.marker = marker;
        ++cursor.delivered;
    }
    return contact;
}

const anim::ActionClip* Select(anim::ActionStyle style,
                               const App::FigureMotion& motion,
                               ActionPlayback& state,
                               ActionCursor& cursor,
                               bool& contact) {
    const auto& set = *state.generation;
    const auto* input = motion.action;
    auto& output = state.output;
    output.count = 0;
    output.inHand = input ? input->inHand : motion.holding;
    if (!input || !std::isfinite(input->progress) || motion.lying ||
        (input->stop != ActionStop::None &&
         !(input->stop == ActionStop::Cancel && input->committed))) {
        if (input && input->stop == ActionStop::CustodyLost) {
            output.inHand = false;
        }
        cursor.current.reset();
        cursor.queued.reset();
        cursor.closing = -1;
        return nullptr;
    }
    const auto& id = input->current;
    const bool full = CanPlantAction(motion.speed, motion.lying, input->allowFull);
    if (cursor.current && (id.sequence > cursor.sequence || !id.sequence)) {
        cursor.closing = std::max(cursor.closing, input->previousProgress);
        if (cursor.closing >= 0) {
            const auto& old = *cursor.current;
            const auto* outgoing = set.Find(old.item, old.action, style, old.full && full);
            if (outgoing && outgoing->markers == old.markers &&
                Deliver(cursor, *outgoing, cursor.closing, output)) {
                contact = true;
                return outgoing;
            }
            cursor.closing = -1;
        }
    }
    if (!id.sequence || id.sequence < cursor.sequence) {
        cursor.queued.reset();
        if (!id.sequence) {
            cursor.current.reset();
        }
        return nullptr;
    }
    const auto* queued = cursor.queuedSequence == id.sequence ? cursor.queued.get() : nullptr;
    const auto* known = id.sequence == cursor.sequence ? cursor.current.get() : queued;
    const auto* clip = known && id.item.empty() && id.action.empty()
                           ? set.Find(known->item, known->action, style, full)
                           : set.Find(id.item, id.action, style, full);
    if (!clip || (known && (known->item != clip->item || known->action != clip->action))) {
        cursor.queued.reset();
        return nullptr;
    }
    const bool joining = cursor.sequence == 0;
    const bool remap =
        id.sequence == cursor.sequence && known && known != clip && known->markers != clip->markers;
    if (id.sequence != cursor.sequence) {
        cursor.sequence = id.sequence;
        cursor.furthest = 0;
        cursor.delivered = 0;
        cursor.queued.reset();
        cursor.closing = -1;
    }
    if (cursor.current.get() != clip) {
        cursor.current = {state.generation, clip};
    }
    if (!cursor.queued && input->accepted.sequence > cursor.sequence) {
        const auto& next = input->accepted;
        if (const auto* accepted = set.Find(next.item, next.action, style, false)) {
            cursor.queued = {state.generation, accepted};
            cursor.queuedSequence = next.sequence;
        }
    }
    const bool scheduled = Scheduled(*input, *clip);
    for (std::size_t i = 0; i < clip->markers.size(); ++i) {
        cursor.times[i] = scheduled ? input->eventTimes[i] : clip->Progress(clip->markers[i].frame);
    }
    cursor.progress = std::clamp(input->progress, 0.0f, 1.0f);
    output.frame = ScheduledFrame(cursor, *clip);
    if ((joining && cursor.progress > 0) || remap) {
        const float history = joining ? cursor.progress : cursor.furthest;
        cursor.delivered = 0;
        cursor.closing = -1;
        while (cursor.delivered < clip->markers.size() &&
               cursor.times[cursor.delivered] <= history) {
            ++cursor.delivered;
        }
    }
    cursor.furthest = std::max(cursor.furthest, cursor.progress);
    const float through = std::max(cursor.progress, cursor.closing);
    cursor.closing = -1;
    contact = Deliver(cursor, *clip, through, output);
    return clip;
}

glm::quat Rotation(const anim::JointPose& pose) {
    const auto& r = pose.rotation;
    return glm::normalize(glm::quat(r[3], r[0], r[1], r[2]));
}

// Capture the velocity of the pose actually shown, including any unfinished transition.
// Keep angular velocity in the joint's tangent space, independent of quaternion sign.
void Capture(const anim::JointPose& before,
             const anim::JointPose& last,
             float step,
             anim::JointPose& velocity) {
    const float inverse = step > 0 ? 1.0f / step : 0.0f;
    auto delta = glm::conjugate(Rotation(before)) * Rotation(last);
    if (delta.w < 0) {
        delta = -delta;
    }
    const glm::vec3 axis(delta.x, delta.y, delta.z);
    const float length = glm::length(axis);
    const float speed = length > 1e-6f ? 2 * std::atan2(length, delta.w) / length : 2;
    for (int c = 0; c < 3; ++c) {
        velocity.rotation[c] = axis[c] * speed * inverse;
        velocity.translation[c] = (last.translation[c] - before.translation[c]) * inverse;
        velocity.scale[c] = (last.scale[c] - before.scale[c]) * inverse;
    }
}

void Carry(const anim::JointPose& origin,
           const anim::JointPose& velocity,
           float seconds,
           float weight,
           anim::BodyQuat& arc,
           anim::JointPose& target) {
    const auto& w = velocity.rotation;
    const glm::vec3 omega(w[0], w[1], w[2]);
    const float speed = glm::length(omega);
    auto turn = Rotation(origin);
    if (speed > 0) {
        turn *= glm::angleAxis(speed * seconds, omega / speed);
    }
    // Pick the shortest arc once. As the live target passes a half turn, stay on
    // that branch instead of suddenly blending the other way around the joint.
    auto delta = glm::conjugate(turn) * Rotation(target);
    if (glm::dot(delta, glm::quat(arc[3], arc[0], arc[1], arc[2])) < 0) {
        delta = -delta;
    }
    arc = {delta.x, delta.y, delta.z, delta.w};
    if (seconds == 0) {
        target = origin;
        return;
    }
    const glm::vec3 axis(delta.x, delta.y, delta.z);
    const float length = glm::length(axis);
    if (length > 0) {
        turn *= glm::angleAxis(weight * 2 * std::atan2(length, delta.w), axis / length);
    }
    const auto blended = glm::normalize(turn);
    target.rotation[0] = blended.x;
    target.rotation[1] = blended.y;
    target.rotation[2] = blended.z;
    target.rotation[3] = blended.w;
    for (int c = 0; c < 3; ++c) {
        const float t = origin.translation[c] + velocity.translation[c] * seconds;
        const float s = origin.scale[c] + velocity.scale[c] * seconds;
        target.translation[c] = std::lerp(t, target.translation[c], weight);
        target.scale[c] = std::lerp(s, target.scale[c], weight);
    }
}

void StoreRotation(anim::JointPose& joint, const glm::quat& q) {
    joint.rotation[0] = q.x;
    joint.rotation[1] = q.y;
    joint.rotation[2] = q.z;
    joint.rotation[3] = q.w;
}

glm::vec3 Vector(const float* v) {
    return {v[0], v[1], v[2]};
}

anim::JointPose Compose(const anim::JointPose& parent, const anim::JointPose& local) {
    anim::JointPose result;
    const auto turn = Rotation(parent);
    const auto position =
        Vector(parent.translation) + turn * (Vector(parent.scale) * Vector(local.translation));
    StoreRotation(result, turn * Rotation(local));
    for (int c = 0; c < 3; ++c) {
        result.translation[c] = position[c];
        result.scale[c] = parent.scale[c] * local.scale[c];
    }
    return result;
}

void ToModel(const anim::Skeleton& skeleton, const anim::Pose& local, anim::Pose& model) {
    for (std::size_t j = 0; j < local.joints.size(); ++j) {
        const auto parent = static_cast<std::size_t>(skeleton.joints[j].parentIndex);
        model.joints[j] =
            parent < j ? Compose(model.joints[parent], local.joints[j]) : local.joints[j];
    }
}

void ToLocal(const anim::JointPose& parent, const anim::JointPose& model, anim::JointPose& out) {
    const auto inverse = glm::conjugate(Rotation(parent));
    const auto delta = inverse * (Vector(model.translation) - Vector(parent.translation));
    StoreRotation(out, inverse * Rotation(model));
    for (int c = 0; c < 3; ++c) {
        if (std::abs(parent.scale[c]) > 1e-8f) {
            out.translation[c] = delta[c] / parent.scale[c];
            out.scale[c] = model.scale[c] / parent.scale[c];
        }
    }
}

template<typename F>
void MapCurves(ActionCurves& out, const ActionCurves& a, const ActionCurves& b, F apply) {
    const auto map = [&](auto member) {
        for (std::size_t i = 0; i < (out.*member).size(); ++i) {
            (out.*member)[i] = apply((out.*member)[i], (a.*member)[i], (b.*member)[i]);
        }
    };
    map(&ActionCurves::camera);
    map(&ActionCurves::pivotDegrees);
    map(&ActionCurves::pivotMetres);
}

void Transition(ActionPlayback& state,
                const ActionCursor& cursor,
                const anim::Skeleton& skeleton,
                const anim::ActionClip* old,
                const anim::ActionClip* outgoingUpper,
                bool changed,
                float seconds,
                bool planted,
                anim::Pose& out) {
    const auto* clip = state.output.clip;
    if (changed && state.history) {
        state.elapsed = 0;
        state.duration = 0.08f;
        state.originCurves = state.lastCurves;
        MapCurves(state.curveVelocity,
                  state.previousCurves,
                  state.lastCurves,
                  [&](float, float before, float last) {
                      return state.lastStep > 0 ? (last - before) / state.lastStep : 0.0f;
                  });
        ToModel(skeleton, state.previous, state.sample);
        ToModel(skeleton, state.last, state.origin);
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            const bool incoming = clip && clip->mask.weights[j] > 0;
            const bool upper =
                (outgoingUpper && outgoingUpper->mask.weights[j] > 0) || state.fading[j] == 1;
            const bool lower = (old && old->mask.weights[j] > 0) || state.fading[j] == 2;
            if (upper || (incoming && !clip->full)) {
                state.fading[j] = 1;
            } else if (incoming || (lower && planted && !clip)) {
                state.fading[j] = 2;
            } else {
                state.fading[j] = 0;
            }
            if (state.fading[j]) {
                state.arcs[j] = {0, 0, 0, 1};
                Capture(state.sample.joints[j],
                        state.origin.joints[j],
                        state.lastStep,
                        state.velocity.joints[j]);
            }
        }
        if (clip) {
            for (std::size_t i = cursor.delivered; i < clip->markers.size(); ++i) {
                if (clip->markers[i].kind == anim::ActionEvent::Hit &&
                    cursor.times[i] > cursor.progress) {
                    const float remaining = (cursor.times[i] - cursor.progress) *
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
        MapCurves(state.output,
                  state.originCurves,
                  state.curveVelocity,
                  [&](float target, float origin, float velocity) {
                      return std::lerp(origin + velocity * state.elapsed, target, weight);
                  });
        // Blend the displayed frames before removing the new parent's transform. The
        // pelvis may already belong entirely to gait on the first picture of this fade.
        ToModel(skeleton, out, state.sample);
        auto& model = state.sample.joints;
        const auto root = state.generation->clips.front().root;
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            const auto parent = static_cast<std::size_t>(skeleton.joints[j].parentIndex);
            auto& local = out.joints[j];
            if (!planted && state.fading[j] == 2) {
                state.fading[j] = 0;
            }
            if (!state.fading[j]) {
                if (parent < j) {
                    model[j] = Compose(model[parent], local);
                }
                continue;
            }
            const auto translation = std::to_array(local.translation);
            Carry(state.origin.joints[j],
                  state.velocity.joints[j],
                  state.elapsed,
                  weight,
                  state.arcs[j],
                  model[j]);
            if (parent < j) {
                ToLocal(model[parent], model[j], local);
            } else {
                local = model[j];
            }
            // Preserve simulated displacement before converting descendants back to local.
            if (j == root) {
                std::ranges::copy(translation, local.translation);
                model[j] = parent < j ? Compose(model[parent], local) : local;
            }
        }
    } else if (state.duration > 0 || changed) {
        state.duration = 0;
        std::ranges::fill(state.fading, 0);
    }
    if (!state.duration && !clip) {
        state.output.curveClip = nullptr;
    }
    if (!state.history) {
        state.previous = out;
        state.previousCurves = state.output;
        state.lastStep = 0;
    } else if (seconds > 0) {
        state.previous.joints.swap(state.last.joints);
        state.previous.morphWeights.swap(state.last.morphWeights);
        state.previousCurves = state.lastCurves;
        state.lastStep = seconds;
    }
    state.last = out;
    state.lastCurves = state.output;
    state.history = true;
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
    const auto* clip = Select(m_style, motion, state, cursor, contact);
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
               std::max(0.0f, seconds),
               CanPlantAction(motion.speed, motion.lying, true),
               out);
}

} // namespace Luminumbra::Client
