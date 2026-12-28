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
             double limit,
             double minBaseScale = 1.0,
             double maxBaseScale = 1.0) {
    // The item's dimensions are in metres. Its rigid basis strips the rig's scale.
    const auto left = anim::BodyQuatNormalize(a);
    const auto right = anim::BodyQuatNormalize(b);
    if (row.tip) {
        const auto offset = TipOffset(row, frame);
        const auto x = anim::BodyQuatRotate(left, offset);
        const auto y = anim::BodyQuatRotate(right, offset);
        // The error is the norm of an affine function of model * ancestor scale. Its
        // maximum is at an endpoint, and the two contributions may cancel at either end.
        const auto fits = [&](double ratio) {
            std::array<double, 3> delta{};
            for (size_t c = 0; c < 3; ++c) {
                delta[c] = ratio * grip[c] + static_cast<double>(x[c]) - y[c];
            }
            return Length(delta) <= limit;
        };
        const double lowScale = std::min(anim::kMinActionModelScale / scale, 1.0) * minBaseScale;
        return fits(maxBaseScale) && fits(lowScale);
    }
    // Older sets have no blade geometry. Bound every direction within one metre of
    // the grip by the chord of the relative rotation plus the grip displacement.
    const auto turn = anim::BodyQuatMultiply(anim::BodyQuatConjugate(left), right);
    return Length(grip) * maxBaseScale + 2 * Length({turn[0], turn[1], turn[2]}) <= limit;
}

// Exact minimum and maximum singular values of the upper-left 3x3 linear block of a
// column-major 4x4 transform matrix (via eigenvalues of symmetric A^T A).
std::pair<double, double> LinearScaleBounds(const float* m) {
    const auto dotCol = [&](size_t a, size_t b) {
        return static_cast<double>(m[4 * a + 0]) * m[4 * b + 0] +
               static_cast<double>(m[4 * a + 1]) * m[4 * b + 1] +
               static_cast<double>(m[4 * a + 2]) * m[4 * b + 2];
    };
    const double b00 = dotCol(0, 0);
    const double b11 = dotCol(1, 1);
    const double b22 = dotCol(2, 2);
    const double b01 = dotCol(0, 1);
    const double b02 = dotCol(0, 2);
    const double b12 = dotCol(1, 2);
    const double p1 = b01 * b01 + b02 * b02 + b12 * b12;
    if (p1 <= 1e-18) {
        const double lo = std::max(0.0, std::min({b00, b11, b22}));
        const double hi = std::max(0.0, std::max({b00, b11, b22}));
        return {std::sqrt(lo), std::sqrt(hi)};
    }
    const double q = (b00 + b11 + b22) / 3.0;
    const double d0 = b00 - q;
    const double d1 = b11 - q;
    const double d2 = b22 - q;
    const double p2 = d0 * d0 + d1 * d1 + d2 * d2 + 2.0 * p1;
    const double p = std::sqrt(p2 / 6.0);
    if (!(p > 0.0)) {
        const double s = std::sqrt(std::max(0.0, q));
        return {s, s};
    }
    const double invP = 1.0 / p;
    const double c00 = d0 * invP;
    const double c11 = d1 * invP;
    const double c22 = d2 * invP;
    const double c01 = b01 * invP;
    const double c02 = b02 * invP;
    const double c12 = b12 * invP;
    const double det = c00 * (c11 * c22 - c12 * c12) - c01 * (c01 * c22 - c12 * c02) +
                       c02 * (c01 * c12 - c11 * c02);
    const double r = std::clamp(0.5 * det, -1.0, 1.0);
    const double phi = std::acos(r) / 3.0;
    const double eigMax = q + 2.0 * p * std::cos(phi);
    const double eigMin = q + 2.0 * p * std::cos(phi + 2.0 * std::numbers::pi_v<double> / 3.0);
    return {std::sqrt(std::max(0.0, eigMin)), std::sqrt(std::max(0.0, eigMax))};
}

bool SameRelevantBasePose(const anim::Pose& a,
                          const anim::Pose& b,
                          const anim::ActionClip& source) {
    for (size_t j = 0; j < a.joints.size(); ++j) {
        if (source.mask.weights[j] >= 1.0f) {
            continue;
        }
        const auto& ja = a.joints[j];
        const auto& jb = b.joints[j];
        for (int c = 0; c < 3; ++c) {
            if (std::abs(ja.translation[c] - jb.translation[c]) > 1e-6f ||
                std::abs(ja.scale[c] - jb.scale[c]) > 1e-6f) {
                return false;
            }
        }
        for (int c = 0; c < 4; ++c) {
            if (std::abs(ja.rotation[c] - jb.rotation[c]) > 1e-6f) {
                return false;
            }
        }
    }
    return true;
}

double PartialMaskExcursion(const anim::Pose& pose,
                            const anim::Pose& bind,
                            const anim::ActionClip& source) {
    double total = 0.0;
    for (size_t j = 0; j < pose.joints.size(); ++j) {
        const float w = source.mask.weights[j];
        if (!(w > 0.0f && w < 1.0f)) {
            continue;
        }
        const auto& p = pose.joints[j];
        const auto& b = bind.joints[j];
        double dot = 0.0;
        for (int c = 0; c < 4; ++c) {
            dot += static_cast<double>(p.rotation[c]) * b.rotation[c];
        }
        total += 1.0 - std::min(1.0, std::abs(dot));
        for (int c = 0; c < 3; ++c) {
            total += std::abs(static_cast<double>(p.translation[c]) - b.translation[c]);
            total += std::abs(static_cast<double>(p.scale[c]) - b.scale[c]);
        }
    }
    return total;
}

struct MovementEnvelope {
    std::vector<anim::Pose> bases; // independent phases + extremal poses across all movements
    std::vector<double> minScale;  // conservative unmasked-ancestor min scale per joint
    std::vector<double> maxScale;  // conservative unmasked-ancestor max scale per joint
};

MovementEnvelope AnalyzeMovements(const anim::Skeleton& skeleton,
                                  const anim::ActionClip& source,
                                  const anim::Pose& bind,
                                  std::span<const anim::AnimationClip> movements) {
    const size_t jointCount = skeleton.joints.size();
    MovementEnvelope env;
    env.minScale.assign(jointCount, 1.0);
    env.maxScale.assign(jointCount, 1.0);
    if (movements.empty()) {
        return env;
    }

    // For each joint, find the deepest ancestor whose entire chain to the root is unmasked.
    // A scale applied at that ancestor scales every descendant's displacement independently of
    // phase.
    std::vector<uint8_t> pureUnmasked(jointCount, 0);
    std::vector<int> unmaskedAncestor(jointCount, -1);
    std::vector<uint8_t> affectsMasked(jointCount, 0);
    for (size_t j = 0; j < jointCount; ++j) {
        const int parent = skeleton.joints[j].parentIndex;
        const bool parentPure = parent < 0 || pureUnmasked[static_cast<size_t>(parent)] != 0;
        if (parentPure && source.mask.weights[j] == 0.0f) {
            pureUnmasked[j] = 1;
            unmaskedAncestor[j] = static_cast<int>(j);
        } else if (parent >= 0) {
            unmaskedAncestor[j] = unmaskedAncestor[static_cast<size_t>(parent)];
        }
    }
    for (size_t j = 0; j < jointCount; ++j) {
        if (source.mask.weights[j] > 0.0f && unmaskedAncestor[j] >= 0) {
            affectsMasked[static_cast<size_t>(unmaskedAncestor[j])] = 1;
        }
    }

    std::vector<double> ancestorMin(jointCount, 1.0);
    std::vector<double> ancestorMax(jointCount, 1.0);
    std::vector<float> globals;
    anim::Pose sample;
    const auto addUniqueBase = [&](const anim::Pose& candidate) {
        if (SameRelevantBasePose(candidate, bind, source)) {
            return;
        }
        for (const auto& existing : env.bases) {
            if (SameRelevantBasePose(candidate, existing, source)) {
                return;
            }
        }
        env.bases.push_back(candidate);
    };

    for (const auto& movement : movements) {
        std::vector<float> phases;
        phases.push_back(0.0f);
        if (movement.duration > 0.0f) {
            const uint32_t steps =
                std::clamp(static_cast<uint32_t>(std::ceil(movement.duration * 120.0f)), 16u, 480u);
            phases.reserve(steps + 32);
            for (uint32_t i = 1; i <= steps; ++i) {
                phases.push_back(movement.duration * static_cast<float>(i) /
                                 static_cast<float>(steps));
            }
            for (const auto& track : movement.tracks) {
                for (const float t : track.times) {
                    if (std::isfinite(t)) {
                        phases.push_back(std::clamp(t, 0.0f, movement.duration));
                    }
                }
            }
            std::ranges::sort(phases);
            phases.erase(std::unique(phases.begin(),
                                     phases.end(),
                                     [](float a, float b) { return std::abs(a - b) <= 1e-6f; }),
                         phases.end());
        }

        double bestMaxScale = 1.0;
        double bestMinScale = 1.0;
        double bestExcursion = 0.0;
        anim::Pose maxScalePose = bind;
        anim::Pose minScalePose = bind;
        anim::Pose maxExcursionPose = bind;
        bool hasMaxScale = false;
        bool hasMinScale = false;
        bool hasExcursion = false;

        for (const float phase : phases) {
            anim::SamplePoseInto(skeleton, movement, phase, sample);
            anim::ComputeGlobalMatrices(skeleton, sample, globals);
            for (size_t j = 0; j < jointCount; ++j) {
                if (!affectsMasked[j]) {
                    continue;
                }
                const auto [sMin, sMax] = LinearScaleBounds(&globals[j * 16]);
                ancestorMin[j] = std::min(ancestorMin[j], sMin);
                ancestorMax[j] = std::max(ancestorMax[j], sMax);
                if (sMax > bestMaxScale + 1e-7) {
                    bestMaxScale = sMax;
                    maxScalePose = sample;
                    hasMaxScale = true;
                }
                if (sMin < bestMinScale - 1e-7) {
                    bestMinScale = sMin;
                    minScalePose = sample;
                    hasMinScale = true;
                }
            }
            const double excursion = PartialMaskExcursion(sample, bind, source);
            if (excursion > bestExcursion + 1e-7) {
                bestExcursion = excursion;
                maxExcursionPose = sample;
                hasExcursion = true;
            }
        }

        // Evaluate representative independent phases across the full gait cycle plus
        // every exact scale and partial-mask extremum discovered above.
        constexpr uint32_t kIndependentPhases = 4;
        for (uint32_t i = 0; i < kIndependentPhases; ++i) {
            const float phase = movement.duration > 0.0f
                                    ? movement.duration * static_cast<float>(i) /
                                          static_cast<float>(kIndependentPhases)
                                    : 0.0f;
            anim::SamplePoseInto(skeleton, movement, phase, sample);
            addUniqueBase(sample);
            if (movement.duration <= 0.0f) {
                break;
            }
        }
        if (hasMaxScale) {
            addUniqueBase(maxScalePose);
        }
        if (hasMinScale) {
            addUniqueBase(minScalePose);
        }
        if (hasExcursion) {
            addUniqueBase(maxExcursionPose);
        }
    }

    for (size_t j = 0; j < jointCount; ++j) {
        if (unmaskedAncestor[j] >= 0) {
            const auto a = static_cast<size_t>(unmaskedAncestor[j]);
            env.minScale[j] = ancestorMin[a];
            env.maxScale[j] = ancestorMax[a];
        }
    }
    return env;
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
        source.mask.weights.size() != skeleton.joints.size() ||
        source.grip.joint >= skeleton.joints.size() ||
        source.contact.joint >= skeleton.joints.size()) {
        return false;
    }
    const auto bind = anim::MakeBindPose(skeleton);
    const auto envelope = AnalyzeMovements(skeleton, source, bind, movements);
    anim::Pose sampleA;
    anim::Pose sampleB;
    anim::Pose a;
    anim::Pose b;
    anim::Pose scratch;
    std::vector<float> left;
    std::vector<float> right;
    anim::BodyModelPose modelA;
    anim::BodyModelPose modelB;
    const auto fits =
        [&](const anim::Pose& x, const anim::Pose& y, float frame, bool hit, bool useEnvelope) {
            anim::ComputeGlobalMatrices(skeleton, x, left);
            anim::ComputeGlobalMatrices(skeleton, y, right);
            anim::ComputeBodyModelPose(skeleton, x, modelA);
            anim::ComputeBodyModelPose(skeleton, y, modelB);
            const double limit = hit ? 0.0005 : 0.001;
            const auto delta = [&](size_t j, const anim::BodyVec3& offset) {
                return Displacement(&left[j * 16], &right[j * 16], offset, modelScale);
            };
            for (size_t j = 0; j < x.joints.size(); ++j) {
                const double scaleBound = useEnvelope ? envelope.maxScale[j] : 1.0;
                if (!RotationFits(x.joints[j].rotation, y.joints[j].rotation) ||
                    !RotationFits(modelA.rotation[j].data(), modelB.rotation[j].data()) ||
                    !(Length(delta(j, {})) * scaleBound <= limit)) {
                    return false;
                }
            }
            const auto joint = source.grip.joint;
            const auto contactJoint = source.contact.joint;
            const double gripMax = useEnvelope ? envelope.maxScale[joint] : 1.0;
            const double gripMin = useEnvelope ? envelope.minScale[joint] : 1.0;
            const double contactMax = useEnvelope ? envelope.maxScale[contactJoint] : 1.0;
            const auto grip = delta(joint, source.grip.offset);
            return Length(grip) * gripMax <= limit &&
                   Length(delta(contactJoint, source.contact.offset)) * contactMax <= limit &&
                   TipFits(source,
                           frame,
                           grip,
                           modelA.rotation[joint],
                           modelB.rotation[joint],
                           modelScale,
                           hit ? 0.001 : 0.002,
                           gripMin,
                           gripMax);
        };
    const auto check = [&](float time, float frame, bool hit) {
        anim::SamplePoseInto(skeleton, *source.clip, time, sampleA);
        anim::SamplePoseInto(skeleton, decoded, time, sampleB);
        const auto layered = [&](const anim::Pose& base, bool useEnvelope) {
            return anim::ApplyActionLayer(source, base, sampleA, a, &scratch) &&
                   anim::ApplyActionLayer(source, base, sampleB, b, &scratch) &&
                   fits(a, b, frame, hit, useEnvelope);
        };
        if (!fits(sampleA, sampleB, frame, hit, false) || !layered(bind, true)) {
            return false;
        }
        for (const auto& base : envelope.bases) {
            if (!layered(base, false)) {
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
    // The grid above can step over a key that sits closer to its neighbours than 1/480 s, so
    // every key of either clip inside the range is checked as well. This is exact only for a
    // translation track on its own: its difference is piecewise linear with corners at the keys.
    // Rotation tracks (slerp, then the chain of joints) and layer blends are not linear between
    // keys, so for them the bound is still a sampled one.
    const float endTime = static_cast<float>(source.last) / rate;
    std::vector<float> keyTimes;
    for (const anim::AnimationClip* clip : {source.clip.get(), &decoded}) {
        for (const auto& track : clip->tracks) {
            for (const float t : track.times) {
                if (std::isfinite(t) && t >= start && t <= endTime) {
                    keyTimes.push_back(t);
                }
            }
        }
    }
    std::ranges::sort(keyTimes);
    keyTimes.erase(std::unique(keyTimes.begin(), keyTimes.end()), keyTimes.end());
    for (const float time : keyTimes) {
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
