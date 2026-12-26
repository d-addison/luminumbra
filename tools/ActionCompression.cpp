#include "ActionCompression.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <utility>
#include <vector>

namespace Luminumbra::Authoring {
namespace {

namespace anim = luminumbra::animation;

bool RotationFits(const float* a, const float* b) {
    double aa = 0;
    double bb = 0;
    double ab = 0;
    for (size_t c = 0; c < 4; ++c) {
        aa += static_cast<double>(a[c]) * a[c];
        bb += static_cast<double>(b[c]) * b[c];
        ab += static_cast<double>(a[c]) * b[c];
    }
    constexpr double cosine = 0.9999976201773518; // cos(0.25 degrees / 2)
    return aa > 0 && bb > 0 && ab * ab >= cosine * cosine * aa * bb;
}

// Final displacement of a joint or socket, including the character pack's model scale.
std::array<double, 3>
Displacement(const float* a, const float* b, const anim::BodyVec3& offset, double scale) {
    std::array<double, 3> delta{};
    for (size_t c = 0; c < 3; ++c) {
        double d = static_cast<double>(a[12 + c]) - b[12 + c];
        for (size_t j = 0; j < 3; ++j) {
            d += static_cast<double>(offset[j]) * (a[4 * j + c] - b[4 * j + c]);
        }
        delta[c] = scale * d;
    }
    return delta;
}

double Length(const std::array<double, 3>& delta) {
    return std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
}

anim::BodyVec3 TipOffset(const anim::ActionClip& row, float frame) {
    auto point = row.tip->point;
    for (int index = row.tip->pivot; index >= 0;) {
        const auto& part = row.pivots.at(static_cast<size_t>(index));
        const auto value = part.Sample(frame);
        if (part.translate) {
            for (size_t c = 0; c < 3; ++c) {
                point[c] += value * part.axis[c];
            }
        } else {
            for (size_t c = 0; c < 3; ++c) {
                point[c] -= part.point[c];
            }
            const auto turn =
                anim::BodyQuatAxisAngle(part.axis, value * std::numbers::pi_v<float> / 180);
            point = anim::BodyQuatRotate(turn, point);
            for (size_t c = 0; c < 3; ++c) {
                point[c] += part.point[c];
            }
        }
        index = part.parent;
    }
    return anim::BodyQuatRotate(row.grip.rotation, point);
}

bool TipFits(const anim::ActionClip& row,
             float frame,
             const std::array<double, 3>& grip,
             const anim::BodyQuat& a,
             const anim::BodyQuat& b,
             double scale,
             double limit) {
    // The item's dimensions are in metres. Its rigid basis strips the rig's scale.
    const auto left = anim::BodyQuatNormalize(a);
    const auto right = anim::BodyQuatNormalize(b);
    if (row.tip) {
        const auto offset = TipOffset(row, frame);
        const auto x = anim::BodyQuatRotate(left, offset);
        const auto y = anim::BodyQuatRotate(right, offset);
        // The error is the norm of an affine function of model scale. Its maximum
        // is at an endpoint, and the two contributions may cancel at either end.
        const auto fits = [&](double ratio) {
            std::array<double, 3> delta{};
            for (size_t c = 0; c < 3; ++c) {
                delta[c] = ratio * grip[c] + static_cast<double>(x[c]) - y[c];
            }
            return Length(delta) <= limit;
        };
        return fits(1) && fits(std::min(anim::kMinActionModelScale / scale, 1.0));
    }
    // Older sets have no blade geometry. Bound every direction within one metre of
    // the grip by the chord of the relative rotation plus the grip displacement.
    const auto turn = anim::BodyQuatMultiply(anim::BodyQuatConjugate(left), right);
    return Length(grip) + 2 * Length({turn[0], turn[1], turn[2]}) <= limit;
}

// Keep both neighbours of every anchor. In particular an off-grid hit between
// keys must still use the original pair, even if the track is almost constant.
bool Anchored(const anim::ActionSet& set, const std::string& name, float left, float right) {
    bool covered = false;
    for (const auto& row : set.clips) {
        if (row.name != name) {
            continue;
        }
        const auto rate = static_cast<float>(row.rate);
        const auto inside = [&](uint32_t frame) {
            const float t = static_cast<float>(frame) / rate;
            return left <= t && t <= right;
        };
        if (inside(row.first) || inside(row.last) ||
            std::ranges::any_of(row.markers, [&](const auto& m) { return inside(m.frame); })) {
            return true;
        }
        if (left >= static_cast<float>(row.first) / rate &&
            right <= static_cast<float>(row.last) / rate) {
            covered = true;
        }
    }
    // Another use of this clip may rely on keys outside the checked subranges.
    return !covered;
}

bool Redundant(const anim::AnimTrack& track, size_t i, float tolerance) {
    const size_t width = track.header.componentCount;
    const float* mid = track.values.data() + i * width;
    const float* a = mid - width;
    const float* b = mid + width;
    const float u =
        (track.times[i] - track.times[i - 1]) / (track.times[i + 1] - track.times[i - 1]);
    std::array<float, 4> estimated{};
    if (width == 4) {
        anim::NlerpRotation(a, b, u, estimated.data());
    }
    for (size_t c = 0; c < width; ++c) {
        if ((mid[c] > a[c] && mid[c] > b[c]) || (mid[c] < a[c] && mid[c] < b[c])) {
            return false;
        }
        const float prediction = width == 4 ? estimated[c] : a[c] + u * (b[c] - a[c]);
        if (std::abs(mid[c] - prediction) > tolerance) {
            return false;
        }
    }
    return true;
}

void Reduce(const anim::ActionSet& set,
            const std::string& name,
            anim::AnimTrack& track,
            float tolerance) {
    if (track.interpolation != anim::AnimInterpolation::Linear ||
        track.header.targetType == static_cast<uint32_t>(anim::AnimTargetType::Weights)) {
        return;
    }
    const size_t width = track.header.componentCount;
    size_t count = track.times.size();
    while (count > 2) {
        size_t kept = 1;
        bool skipped = false;
        for (size_t i = 1; i < count; ++i) {
            if (!skipped && i + 1 < count && Redundant(track, i, tolerance) &&
                !Anchored(set, name, track.times[i - 1], track.times[i + 1])) {
                skipped = true;
                continue;
            }
            skipped = false;
            if (i != kept) {
                track.times[kept] = track.times[i];
                std::copy_n(
                    track.values.data() + i * width, width, track.values.data() + kept * width);
            }
            ++kept;
        }
        if (kept == count) {
            break;
        }
        count = kept;
        track.times.resize(count);
        track.values.resize(count * width);
        track.header.keyCount = static_cast<uint32_t>(count);
    }
}

} // namespace

bool ActionAccuracy(const anim::Skeleton& skeleton,
                    const anim::ActionClip& source,
                    const anim::AnimationClip& decoded,
                    float modelScale,
                    std::span<const anim::AnimationClip> movements) {
    if (!(modelScale > 0) || !std::isfinite(modelScale) || !source.clip || !source.rate ||
        source.first >= source.last || source.clip->duration != decoded.duration ||
        source.grip.joint >= skeleton.joints.size() ||
        source.contact.joint >= skeleton.joints.size()) {
        return false;
    }
    const auto bind = anim::MakeBindPose(skeleton);
    anim::Pose gait;
    anim::Pose sampleA;
    anim::Pose sampleB;
    anim::Pose a;
    anim::Pose b;
    anim::Pose scratch;
    std::vector<float> left;
    std::vector<float> right;
    anim::BodyModelPose modelA;
    anim::BodyModelPose modelB;
    const auto fits = [&](const anim::Pose& x, const anim::Pose& y, float frame, bool hit) {
        anim::ComputeGlobalMatrices(skeleton, x, left);
        anim::ComputeGlobalMatrices(skeleton, y, right);
        anim::ComputeBodyModelPose(skeleton, x, modelA);
        anim::ComputeBodyModelPose(skeleton, y, modelB);
        const double limit = hit ? 0.0005 : 0.001;
        const auto delta = [&](size_t j, const anim::BodyVec3& offset) {
            return Displacement(&left[j * 16], &right[j * 16], offset, modelScale);
        };
        for (size_t j = 0; j < x.joints.size(); ++j) {
            if (!RotationFits(x.joints[j].rotation, y.joints[j].rotation) ||
                !RotationFits(modelA.rotation[j].data(), modelB.rotation[j].data()) ||
                !(Length(delta(j, {})) <= limit)) {
                return false;
            }
        }
        const auto joint = source.grip.joint;
        const auto grip = delta(joint, source.grip.offset);
        return Length(grip) <= limit &&
               Length(delta(source.contact.joint, source.contact.offset)) <= limit &&
               TipFits(source,
                       frame,
                       grip,
                       modelA.rotation[joint],
                       modelB.rotation[joint],
                       modelScale,
                       hit ? 0.001 : 0.002);
    };
    const auto check = [&](float time, float frame, bool hit) {
        anim::SamplePoseInto(skeleton, *source.clip, time, sampleA);
        anim::SamplePoseInto(skeleton, decoded, time, sampleB);
        const auto layered = [&](const anim::Pose& base) {
            return anim::ApplyActionLayer(source, base, sampleA, a, &scratch) &&
                   anim::ApplyActionLayer(source, base, sampleB, b, &scratch) &&
                   fits(a, b, frame, hit);
        };
        if (!fits(sampleA, sampleB, frame, hit) || !layered(bind)) {
            return false;
        }
        for (const auto& movement : movements) {
            const float phase = movement.duration > 0 ? std::fmod(time, movement.duration) : 0;
            anim::SamplePoseInto(skeleton, movement, phase, gait);
            if (!layered(gait)) {
                return false;
            }
        }
        return true;
    };
    const float rate = static_cast<float>(source.rate);
    const float start = static_cast<float>(source.first) / rate;
    for (uint32_t i = 0; i * source.rate < (source.last - source.first) * 480; ++i) {
        const float time = start + static_cast<float>(i) / 480.0f;
        if (!check(time, time * rate, false)) {
            return false;
        }
    }
    for (const auto& marker : source.markers) {
        const auto frame = static_cast<float>(marker.frame);
        if (!check(frame / rate, frame, marker.kind == anim::ActionEvent::Hit)) {
            return false;
        }
    }
    const auto end = static_cast<float>(source.last);
    return check(end / rate, end, false);
}

void ReduceActionKeys(const anim::Skeleton& skeleton,
                      const anim::ActionSet& set,
                      const std::string& name,
                      anim::AnimClipAsset& asset,
                      std::span<const anim::AnimationClip> movements) {
    if (std::ranges::find(set.clips, name, &anim::ActionClip::name) == set.clips.end()) {
        return;
    }
    for (const float tolerance : {0.0001f, 0.00001f, 0.0f}) {
        auto candidate = asset;
        for (auto& track : candidate.tracks) {
            Reduce(set, name, track, tolerance);
        }
        auto decoded = anim::BuildClip(candidate);
        anim::BindClip(skeleton, decoded);
        if (std::ranges::all_of(set.clips, [&](const auto& row) {
                return row.name != name ||
                       ActionAccuracy(
                           skeleton, row, decoded, anim::kMaxActionModelScale, movements);
            })) {
            asset = std::move(candidate);
            return;
        }
    }
    // A failing candidate never replaces the full precision source.
}

} // namespace Luminumbra::Authoring
