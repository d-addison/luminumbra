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
float ScheduledFrame(const ActionPlayback& state, const anim::ActionClip& clip) {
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

void Deliver(ActionPlayback& state, const anim::ActionClip& clip, float progress) {
    // A monotone cursor survives corrections, style-equivalent variants and delayed pictures.
    while (state.delivered < clip.markers.size() && state.times[state.delivered] <= progress) {
        state.output.events[state.output.count++] = {state.sequence,
                                                     clip.markers[state.delivered++]};
    }
}

const anim::ActionClip* Select(const anim::ActionSet& set,
                               anim::ActionStyle style,
                               const App::FigureMotion& motion,
                               ActionPlayback& state) {
    const auto* input = motion.action;
    const auto* old = state.output.clip;
    state.output.count = 0;
    state.output.inHand = input ? input->inHand : motion.holding;
    if (!input || !std::isfinite(input->progress) || motion.lying ||
        (input->stop != ActionStop::None &&
         !(input->stop == ActionStop::Cancel && input->committed))) {
        if (input && input->stop == ActionStop::CustodyLost) {
            state.output.inHand = false;
        }
        state.queued = nullptr;
        return nullptr;
    }
    const auto& id = input->current;
    if (old && (id.sequence > state.sequence || !id.sequence) && input->previousProgress >= 0) {
        Deliver(state, *old, input->previousProgress);
    }
    if (!id.sequence || id.sequence < state.sequence) {
        state.queued = nullptr;
        return nullptr;
    }
    const bool full = CanPlantAction(motion.speed, motion.lying, input->allowFull);
    const auto* queued = state.queuedSequence == id.sequence ? state.queued : nullptr;
    const auto* known = id.sequence == state.sequence ? old : queued;
    const auto* clip = known && id.item.empty() && id.action.empty()
                           ? set.Find(known->item, known->action, style, full)
                           : set.Find(id.item, id.action, style, full);
    if (!clip || (known && (known->item != clip->item || known->action != clip->action))) {
        state.queued = nullptr;
        return nullptr;
    }
    if (id.sequence != state.sequence) {
        state.sequence = id.sequence;
        state.delivered = 0;
        state.queued = nullptr;
    }
    if (!state.queued && input->accepted.sequence > state.sequence) {
        state.queued = set.Find(input->accepted.item, input->accepted.action, style, false);
        state.queuedSequence = input->accepted.sequence;
    }
    const bool scheduled = Scheduled(*input, *clip);
    for (std::size_t i = 0; i < clip->markers.size(); ++i) {
        state.times[i] = scheduled ? input->eventTimes[i] : clip->Progress(clip->markers[i].frame);
    }
    state.progress = std::clamp(input->progress, 0.0f, 1.0f);
    state.output.frame = ScheduledFrame(state, *clip);
    Deliver(state, *clip, state.progress);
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

void Transition(ActionPlayback& state,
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
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            const bool incoming = clip && clip->mask.weights[j] > 0;
            const bool upper =
                (outgoingUpper && outgoingUpper->mask.weights[j] > 0) || state.fading[j] == 1;
            const bool lower = (old && old->mask.weights[j] > 0) || state.fading[j] == 2;
            // Once walking, the new gait owns every support immediately. Keep
            // track of the lower joints in case movement begins during a cancel.
            if (upper || (incoming && !clip->full)) {
                state.fading[j] = 1;
            } else if (incoming || (lower && planted && !clip)) {
                state.fading[j] = 2;
            } else {
                state.fading[j] = 0;
            }
            if (state.fading[j]) {
                state.arcs[j] = {0, 0, 0, 1};
                state.origin.joints[j] = state.last.joints[j];
                Capture(state.previous.joints[j],
                        state.last.joints[j],
                        state.lastStep,
                        state.velocity.joints[j]);
            }
        }
        if (clip) {
            for (std::size_t i = 0; i < clip->markers.size(); ++i) {
                if (clip->markers[i].kind == anim::ActionEvent::Hit &&
                    state.times[i] >= state.progress) {
                    const float remaining = (state.times[i] - state.progress) *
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
        // Both ends have zero weight derivative. At the start only the outgoing
        // velocity survives. At the end only the live target's velocity survives.
        const float u = state.elapsed / state.duration;
        const float weight = u * u * (3 - 2 * u);
        for (std::size_t j = 0; j < out.joints.size(); ++j) {
            if (!planted && state.fading[j] == 2) {
                state.fading[j] = 0;
            } else if (state.fading[j]) {
                Carry(state.origin.joints[j],
                      state.velocity.joints[j],
                      state.elapsed,
                      weight,
                      state.arcs[j],
                      out.joints[j]);
            }
        }
    } else if (state.duration > 0 || changed) {
        state.duration = 0;
        std::ranges::fill(state.fading, 0);
    }
    if (!state.history) {
        state.previous = out;
        state.lastStep = 0;
    } else if (seconds > 0) {
        state.previous.joints.swap(state.last.joints);
        state.previous.morphWeights.swap(state.last.morphWeights);
        state.lastStep = seconds;
    }
    state.last = out;
    state.history = true;
}

} // namespace

void CharacterFigure::Prepare(App::FigurePlay& play, anim::Pose& out) const {
    if (!m_actions) {
        return;
    }
    play.actions = std::make_unique<ActionPlayback>();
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
}

void CharacterFigure::LayerAction(const App::FigureMotion& motion,
                                  float seconds,
                                  ActionPlayback& state,
                                  anim::Pose& out) const {
    const auto* old = state.output.clip;
    const auto sequence = state.sequence;
    const auto progress = state.progress;
    const auto delivered = state.delivered;
    const auto* clip = Select(*m_actions, m_style, motion, state);
    auto& output = state.output;
    output.clip = clip;
    output.pivotDegrees = {};
    const auto root = m_actions->clips.front().root;
    const auto displacement = std::to_array(out.joints[root].translation);
    bool changed = old != clip || state.sequence != sequence || (clip && state.progress < progress);
    if (clip) {
        anim::SamplePoseInto(
            m_skeleton, *clip->clip, output.frame / static_cast<float>(clip->rate), state.sample);
        if (clip->full) {
            // Preserve simulation displacement, including a rotated armature basis.
            std::copy_n(
                out.joints[clip->root].translation, 3, state.sample.joints[clip->root].translation);
        }
        const auto layers = std::to_array<anim::BodyPoseLayer>(
            {{anim::BodyLayerKind::Override, &state.sample, nullptr, &clip->mask, 1.0f}});
        anim::EvaluateBodyLayers(out, layers, out, nullptr, nullptr, &state.scratch);
        for (std::size_t i = 0; i < output.camera.size(); ++i) {
            output.camera[i] = SampleCurve(clip->camera, output.frame, i + 1);
        }
        for (std::size_t i = 0; i < clip->pivots.size(); ++i) {
            output.pivotDegrees[i] = SampleCurve(clip->pivots[i].keys, output.frame, 1);
        }
        // A variable-speed release or a skipped picture can reach contact earlier
        // than the nominal rate predicts. Never ease through an anchor.
        for (std::size_t i = 0; i < clip->markers.size(); ++i) {
            const bool fresh = state.sequence != sequence || i >= delivered;
            if (clip->markers[i].kind == anim::ActionEvent::Hit &&
                state.progress >= state.times[i] &&
                (fresh || progress < state.times[i] || state.progress == state.times[i])) {
                state.duration = 0;
                changed = false;
                std::ranges::fill(state.fading, 0);
                break;
            }
        }
    } else {
        output.frame = 0;
        output.camera = {};
    }
    ApplyLookAndResponse(motion, &state, out);
    const auto* outgoingUpper =
        changed && old && old->full ? m_actions->Find(old->item, old->action, m_style, false) : old;
    Transition(state,
               old,
               outgoingUpper,
               changed,
               std::max(0.0f, seconds),
               CanPlantAction(motion.speed, motion.lying, true),
               out);
    // The outgoing root velocity must not move the body during a planted transition.
    std::ranges::copy(displacement, out.joints[root].translation);
    std::ranges::copy(displacement, state.last.joints[root].translation);
}

} // namespace Luminumbra::Client
