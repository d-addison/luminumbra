#include "ActionCompression.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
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

bool PositionFits(const float* a, const float* b, const anim::BodyVec3& offset, double limit) {
    double squared = 0;
    for (size_t c = 0; c < 3; ++c) {
        double d = static_cast<double>(a[12 + c]) - b[12 + c];
        for (size_t j = 0; j < 3; ++j) {
            d += static_cast<double>(offset[j]) * (a[4 * j + c] - b[4 * j + c]);
        }
        squared += d * d;
    }
    return squared <= limit * limit;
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
                    const anim::AnimationClip& decoded) {
    if (!source.clip || !source.rate || source.first >= source.last ||
        source.clip->duration != decoded.duration || source.grip.joint >= skeleton.joints.size() ||
        source.contact.joint >= skeleton.joints.size()) {
        return false;
    }
    anim::Pose a;
    anim::Pose b;
    std::vector<float> left;
    std::vector<float> right;
    anim::BodyModelPose modelA;
    anim::BodyModelPose modelB;
    const auto check = [&](float time, bool hit) {
        anim::SamplePoseInto(skeleton, *source.clip, time, a);
        anim::SamplePoseInto(skeleton, decoded, time, b);
        anim::ComputeGlobalMatrices(skeleton, a, left);
        anim::ComputeGlobalMatrices(skeleton, b, right);
        anim::ComputeBodyModelPose(skeleton, a, modelA);
        anim::ComputeBodyModelPose(skeleton, b, modelB);
        const double limit = hit ? 0.0005 : 0.001;
        for (size_t j = 0; j < a.joints.size(); ++j) {
            if (!RotationFits(a.joints[j].rotation, b.joints[j].rotation) ||
                !RotationFits(modelA.rotation[j].data(), modelB.rotation[j].data()) ||
                !PositionFits(&left[j * 16], &right[j * 16], {}, limit)) {
                return false;
            }
        }
        for (const auto* socket : {&source.grip, &source.contact}) {
            const size_t index = socket->joint * 16;
            if (!PositionFits(&left[index], &right[index], socket->offset, limit)) {
                return false;
            }
        }
        return true;
    };
    const float rate = static_cast<float>(source.rate);
    const float start = static_cast<float>(source.first) / rate;
    for (uint32_t i = 0; i * source.rate < (source.last - source.first) * 480; ++i) {
        if (!check(start + static_cast<float>(i) / 480.0f, false)) {
            return false;
        }
    }
    for (const auto& marker : source.markers) {
        const float time = static_cast<float>(marker.frame) / rate;
        if (!check(time, marker.kind == anim::ActionEvent::Hit)) {
            return false;
        }
    }
    return check(static_cast<float>(source.last) / rate, false);
}

void ReduceActionKeys(const anim::Skeleton& skeleton,
                      const anim::ActionSet& set,
                      const std::string& name,
                      anim::AnimClipAsset& asset) {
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
                return row.name != name || ActionAccuracy(skeleton, row, decoded);
            })) {
            asset = std::move(candidate);
            return;
        }
    }
    // A failing candidate never replaces the full precision source.
}

} // namespace Luminumbra::Authoring
