#include "BodyRootPath.h"

#include "SkinnedMeshFormat.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace luminumbra::body {
namespace {

using animation::AnimClipAsset;
using animation::AnimInterpolation;
using animation::AnimTargetType;
using animation::AnimTrack;
using animation::Lms2Joint;
using Json = nlohmann::json;

bool Fail(RootPathError& error, const char* rule, std::string message) {
    error = {rule, std::move(message)};
    return false;
}

RootPoint Add(RootPoint a, const RootStep& s) {
    a.x += s.x;
    a.y += s.y;
    a.z += s.z;
    a.yaw += s.yaw;
    return a;
}

RootPoint Sub(const RootPoint& a, const RootPoint& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z, a.yaw - b.yaw};
}

RootPoint Scale(const RootPoint& a, int64_t k) {
    return {a.x * k, a.y * k, a.z * k, a.yaw * k};
}

RootPoint Sum(const std::vector<RootStep>& steps, size_t count) {
    RootPoint p;
    for (size_t i = 0; i < count; ++i)
        p = Add(p, steps[i]);
    return p;
}

bool InRange(const RootPoint& p) {
    return std::llabs(p.x) <= kMaxRootPathMm && std::llabs(p.y) <= kMaxRootPathMm &&
           std::llabs(p.z) <= kMaxRootPathMm && std::llabs(p.yaw) <= kMaxRootPathYaw;
}

RootStep StepBetween(const RootPoint& from, const RootPoint& to) {
    // Both points are range checked, so every difference fits comfortably in 32 bits.
    return {static_cast<int32_t>(to.x - from.x),
            static_cast<int32_t>(to.y - from.y),
            static_cast<int32_t>(to.z - from.z),
            static_cast<int32_t>(to.yaw - from.yaw)};
}

// Round a / b half away from zero; b > 0.
int64_t RoundDiv(int64_t a, int64_t b) {
    return a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b);
}

uint64_t ISqrtFloor(uint64_t v) {
    auto r = static_cast<uint64_t>(std::sqrt(static_cast<long double>(v)));
    while (r * r > v)
        --r;
    while ((r + 1) * (r + 1) <= v)
        ++r;
    return r;
}

uint64_t ISqrtCeil(uint64_t v) {
    const uint64_t r = ISqrtFloor(v);
    return r * r == v ? r : r + 1;
}

// ---------------------------------------------------------------------------------------------
// Clip sampling (double precision; the runtime visual sampler is not involved).
// ---------------------------------------------------------------------------------------------

struct Quat {
    double x = 0, y = 0, z = 0, w = 1;
};

Quat Mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Quat Conj(const Quat& q) {
    return {-q.x, -q.y, -q.z, q.w};
}

Quat Normalize(const Quat& q) {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(n > 1e-12))
        return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

double Dot(const Quat& a, const Quat& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
}

Quat Slerp(const Quat& a, Quat b, double u) {
    double d = Dot(a, b);
    if (d < 0) {
        b = {-b.x, -b.y, -b.z, -b.w};
        d = -d;
    }
    if (d > 0.9995)
        return Normalize({a.x + (b.x - a.x) * u,
                          a.y + (b.y - a.y) * u,
                          a.z + (b.z - a.z) * u,
                          a.w + (b.w - a.w) * u});
    const double theta = std::acos(std::min(d, 1.0));
    const double s = std::sin(theta);
    const double wa = std::sin((1 - u) * theta) / s, wb = std::sin(u * theta) / s;
    return {wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z, wa * a.w + wb * b.w};
}

// Twist of q about model +Y.
Quat TwistY(const Quat& q) {
    const double n = std::sqrt(q.y * q.y + q.w * q.w);
    if (!(n > 1e-12))
        return {};
    return {0, q.y / n, 0, q.w / n};
}

double WrapAngle(double a) {
    constexpr double kTwoPi = 2 * std::numbers::pi;
    a = std::fmod(a, kTwoPi);
    if (a > std::numbers::pi)
        a -= kTwoPi;
    if (a <= -std::numbers::pi)
        a += kTwoPi;
    return a;
}

std::array<double, 4> Sample(const AnimTrack& track, double t) {
    const size_t comps = track.header.componentCount;
    const auto key = [&](size_t i) {
        std::array<double, 4> v{0, 0, 0, 1};
        for (size_t c = 0; c < comps; ++c)
            v[c] = track.values[i * comps + c];
        return v;
    };
    const auto& times = track.times;
    if (t <= times.front())
        return key(0);
    if (t >= times.back())
        return key(times.size() - 1);
    const size_t i =
        static_cast<size_t>(std::upper_bound(times.begin(), times.end(), t) - times.begin()) - 1;
    const auto a = key(i);
    if (track.interpolation == AnimInterpolation::Step)
        return a;
    const auto b = key(i + 1);
    const double u = (t - times[i]) / (double(times[i + 1]) - times[i]);
    if (comps == 3)
        return {a[0] + (b[0] - a[0]) * u, a[1] + (b[1] - a[1]) * u, a[2] + (b[2] - a[2]) * u, 1};
    const Quat q = Slerp({a[0], a[1], a[2], a[3]}, {b[0], b[1], b[2], b[3]}, u);
    return {q.x, q.y, q.z, q.w};
}

constexpr auto kIdentity3 = std::to_array<double>({1, 0, 0, 0, 1, 0, 0, 0, 1});

// The root's ancestors at bind and the root's tracks in one clip.
struct RootSetup {
    std::array<double, 9> linear = kIdentity3;               // model-from-parent, row major
    Quat parent;                                             // model-from-parent rotation
    AnimTrack* translation = nullptr;
    AnimTrack* rotation = nullptr;
    uint32_t ticks = 0;
};

std::array<double, 9> RotationMatrix(const Quat& q) {
    const double xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const double xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const double wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    return {1 - 2 * (yy + zz),
            2 * (xy - wz),
            2 * (xz + wy),
            2 * (xy + wz),
            1 - 2 * (xx + zz),
            2 * (yz - wx),
            2 * (xz - wy),
            2 * (yz + wx),
            1 - 2 * (xx + yy)};
}

std::array<double, 9> MatMul(const std::array<double, 9>& a, const std::array<double, 9>& b) {
    std::array<double, 9> r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k)
                r[i * 3 + j] += a[i * 3 + k] * b[k * 3 + j];
    return r;
}

bool Setup(AnimClipAsset& clip,
           const std::vector<Lms2Joint>& joints,
           uint32_t rootJoint,
           RootSetup& setup,
           RootPathError& error) {
    if (rootJoint >= joints.size())
        return Fail(error, "root.joint", "The root joint is outside the skeleton.");
    std::vector<uint32_t> ancestors;
    std::set<uint32_t> ancestorHashes;
    for (int32_t at = joints[rootJoint].parentIndex; at >= 0; at = joints[at].parentIndex) {
        if (static_cast<size_t>(at) >= joints.size() || ancestors.size() > joints.size())
            return Fail(error, "root.joint", "The root joint has a malformed ancestry.");
        ancestors.push_back(static_cast<uint32_t>(at));
        ancestorHashes.insert(joints[at].nameHash);
    }
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
        const auto& j = joints[*it];
        const Quat q = Normalize(
            {j.localRotation[0], j.localRotation[1], j.localRotation[2], j.localRotation[3]});
        auto local = RotationMatrix(q);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                local[r * 3 + c] *= j.localScale[c];
        setup.linear = MatMul(setup.linear, local);
        setup.parent = Normalize(Mul(setup.parent, q));
    }
    const double scaled = double(clip.header.duration) * kRootTicksPerSecond;
    const auto ticks = std::llround(scaled);
    if (!std::isfinite(scaled) || ticks < 1 || ticks > kMaxRootPathTicks ||
        std::abs(scaled - double(ticks)) > 1e-3)
        return Fail(error,
                    "root.duration",
                    "A root-led clip lasts a whole number of 30 Hz ticks, at most 30 s.");
    setup.ticks = static_cast<uint32_t>(ticks);
    for (auto& track : clip.tracks) {
        if (ancestorHashes.count(track.header.jointNameHash))
            return Fail(error,
                        "root.ancestor",
                        "A root-led clip may not animate an ancestor of the root joint.");
        if (track.header.jointNameHash != joints[rootJoint].nameHash ||
            track.header.targetType == static_cast<uint32_t>(AnimTargetType::Scale))
            continue;
        if (track.interpolation != AnimInterpolation::Linear &&
            track.interpolation != AnimInterpolation::Step)
            return Fail(
                error,
                "root.interpolation",
                "Root translation and rotation in a root-led clip use LINEAR or STEP keys.");
        if (track.header.targetType == static_cast<uint32_t>(AnimTargetType::Translation))
            setup.translation = &track;
        else
            setup.rotation = &track;
    }
    return true;
}

Quat SampleRotation(const AnimTrack& track, double t) {
    const auto v = Sample(track, t);
    return Normalize({v[0], v[1], v[2], v[3]});
}

bool PortableName(const std::string& name) {
    if (name.empty() || name.size() > 64 || name.back() == '.' || name.back() == ' ')
        return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-' || c == '.' || c == ' ';
    });
}

bool HexDigest(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

// Integer in [lo, hi]; refuses floats and out-of-range unsigned values.
bool IntIn(const Json& j, int64_t lo, int64_t hi, int64_t& out) {
    if (!j.is_number_integer())
        return false;
    if (j.is_number_unsigned()) {
        const auto u = j.get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            return false;
        out = static_cast<int64_t>(u);
    } else {
        out = j.get<int64_t>();
    }
    return out >= lo && out <= hi;
}

bool ExactKeys(const Json& j,
               std::initializer_list<const char*> required,
               std::initializer_list<const char*> optional = {}) {
    if (!j.is_object())
        return false;
    for (const char* k : required)
        if (!j.contains(k))
            return false;
    for (const auto& item : j.items()) {
        const auto& key = item.key();
        const auto match = [&](const char* k) {
            return key == k;
        };
        if (std::none_of(required.begin(), required.end(), match) &&
            std::none_of(optional.begin(), optional.end(), match))
            return false;
    }
    return true;
}

bool KnotsFrom(const Json& list, std::vector<RootKnot>& knots) {
    if (!list.is_array() || list.size() < 2 || list.size() > kMaxRootPathTicks + 1)
        return false;
    for (const auto& k : list) {
        if (!k.is_array() || k.size() != 5)
            return false;
        int64_t v[5];
        if (!IntIn(k[0], 0, kMaxRootPathTicks, v[0]))
            return false;
        for (int c = 1; c < 4; ++c)
            if (!IntIn(k[c], -kMaxRootPathMm, kMaxRootPathMm, v[c]))
                return false;
        if (!IntIn(k[4], -kMaxRootPathYaw, kMaxRootPathYaw, v[4]))
            return false;
        knots.push_back({static_cast<uint32_t>(v[0]), {v[1], v[2], v[3], v[4]}});
    }
    return true;
}

} // namespace

RootPoint RootPathPoint(const RootPath& path, uint64_t ticks) {
    const uint64_t n = path.steps.size();
    if (n == 0)
        return {};
    if (!path.loop)
        return Sum(path.steps, static_cast<size_t>(std::min(ticks, n)));
    const RootPoint cycle = Sum(path.steps, static_cast<size_t>(n));
    const RootPoint whole = Scale(cycle, static_cast<int64_t>(ticks / n));
    const RootPoint part = Sum(path.steps, static_cast<size_t>(ticks % n));
    return {whole.x + part.x, whole.y + part.y, whole.z + part.z, whole.yaw + part.yaw};
}

bool RootPathFromKnots(uint16_t actionPath,
                       bool loop,
                       const std::vector<RootKnot>& knots,
                       RootPath& out,
                       RootPathError& error) {
    if (actionPath == 0)
        return Fail(error, "root.action", "Root paths use a positive rig action path ID.");
    if (knots.size() < 2 || knots.front().tick != 0 || !(knots.front().at == RootPoint{}))
        return Fail(error, "root.knots", "Root knots start at tick 0 at the origin.");
    for (size_t i = 1; i < knots.size(); ++i)
        if (knots[i].tick <= knots[i - 1].tick || !InRange(knots[i].at))
            return Fail(error,
                        "root.knots",
                        "Root knot ticks strictly increase and stay within 100 m and 4 turns.");
    const uint32_t ticks = knots.back().tick;
    if (ticks > kMaxRootPathTicks)
        return Fail(error, "root.knots", "A root path lasts at most 30 s.");
    if (loop && knots.back().at.yaw != 0)
        return Fail(error, "root.loop", "A looping root path ends at its start heading.");
    RootPath path;
    path.actionPath = actionPath;
    path.loop = loop;
    path.steps.reserve(ticks);
    RootPoint previous;
    size_t segment = 1;
    for (uint32_t k = 1; k <= ticks; ++k) {
        while (knots[segment].tick < k)
            ++segment;
        const auto& a = knots[segment - 1];
        const auto& b = knots[segment];
        const int64_t span = b.tick - a.tick, done = k - a.tick;
        const auto lerp = [&](int64_t from, int64_t to) {
            return from + RoundDiv((to - from) * done, span);
        };
        const RootPoint at{lerp(a.at.x, b.at.x),
                           lerp(a.at.y, b.at.y),
                           lerp(a.at.z, b.at.z),
                           lerp(a.at.yaw, b.at.yaw)};
        path.steps.push_back(StepBetween(previous, at));
        previous = at;
    }
    out = std::move(path);
    return true;
}

bool ExtractRootPath(const AnimClipAsset& clip,
                     const std::vector<Lms2Joint>& joints,
                     uint32_t rootJoint,
                     bool loop,
                     RootPath& out,
                     RootPathError& error) {
    AnimClipAsset copy = clip; // Setup hands out mutable track pointers.
    RootSetup s;
    if (!Setup(copy, joints, rootJoint, s, error))
        return false;
    std::array<double, 4> t0{0, 0, 0, 1};
    if (s.translation)
        t0 = Sample(*s.translation, 0.0);
    const Quat q0 = Mul(s.parent, s.rotation ? SampleRotation(*s.rotation, 0.0) : Quat{});
    RootPath path;
    path.loop = loop;
    path.steps.reserve(s.ticks);
    RootPoint previous;
    double previousAngle = 0, yaw = 0;
    for (uint32_t k = 1; k <= s.ticks; ++k) {
        const double t = double(k) / kRootTicksPerSecond;
        RootPoint at;
        if (s.translation) {
            const auto v = Sample(*s.translation, t);
            const double d[3] = {v[0] - t0[0], v[1] - t0[1], v[2] - t0[2]};
            double m[3];
            for (size_t r = 0; r < 3; ++r)
                m[r] = s.linear[r * 3] * d[0] + s.linear[r * 3 + 1] * d[1] +
                       s.linear[r * 3 + 2] * d[2];
            at.x = std::llround(m[0] * 1000.0);
            at.y = std::llround(m[1] * 1000.0);
            at.z = std::llround(m[2] * 1000.0);
        }
        if (s.rotation) {
            const Quat delta = Mul(Mul(s.parent, SampleRotation(*s.rotation, t)), Conj(q0));
            const double angle = WrapAngle(2.0 * std::atan2(delta.y, delta.w));
            yaw += WrapAngle(angle - previousAngle);
            previousAngle = angle;
            at.yaw = std::llround(yaw * 180.0 / std::numbers::pi * kRootYawUnitsPerDegree);
        }
        if (!InRange(at))
            return Fail(error,
                        "root.range",
                        "Root motion stays within 100 m and 4 turns of the action start.");
        path.steps.push_back(StepBetween(previous, at));
        previous = at;
    }
    if (loop && previous.yaw != 0)
        return Fail(error, "root.loop", "A looping root-led clip ends at its start heading.");
    out = std::move(path);
    return true;
}

bool StripRootMotion(AnimClipAsset& clip,
                     const std::vector<Lms2Joint>& joints,
                     uint32_t rootJoint,
                     RootPathError& error) {
    RootSetup s;
    if (!Setup(clip, joints, rootJoint, s, error))
        return false;
    if (s.translation) {
        const auto v0 = Sample(*s.translation, 0.0);
        for (size_t i = 0; i < s.translation->times.size(); ++i)
            for (size_t c = 0; c < 3; ++c)
                s.translation->values[i * 3 + c] = static_cast<float>(v0[c]);
    }
    if (s.rotation) {
        auto& values = s.rotation->values;
        const Quat q0 = Mul(s.parent, SampleRotation(*s.rotation, 0.0));
        Quat previous;
        for (size_t i = 0; i < s.rotation->times.size(); ++i) {
            const Quat key =
                Normalize({values[i * 4], values[i * 4 + 1], values[i * 4 + 2], values[i * 4 + 3]});
            const Quat model = Mul(s.parent, key);
            const Quat twist = TwistY(Mul(model, Conj(q0)));
            Quat stripped = Normalize(Mul(Conj(s.parent), Mul(Conj(twist), model)));
            if (i > 0 && Dot(stripped, previous) < 0)
                stripped = {-stripped.x, -stripped.y, -stripped.z, -stripped.w};
            previous = stripped;
            values[i * 4] = static_cast<float>(stripped.x);
            values[i * 4 + 1] = static_cast<float>(stripped.y);
            values[i * 4 + 2] = static_cast<float>(stripped.z);
            values[i * 4 + 3] = static_cast<float>(stripped.w);
        }
    }
    return true;
}

bool CompareRootPaths(const RootPath& reviewed,
                      const RootPath& extracted,
                      int64_t tolerance,
                      RootPathError& error) {
    if (reviewed.steps.size() != extracted.steps.size() || reviewed.loop != extracted.loop)
        return Fail(error,
                    "root.parity",
                    "The clip lasts " + std::to_string(extracted.steps.size()) +
                        " ticks but the reviewed path lasts " +
                        std::to_string(reviewed.steps.size()) + ".");
    RootPoint a, b;
    for (size_t k = 0; k < reviewed.steps.size(); ++k) {
        a = Add(a, reviewed.steps[k]);
        b = Add(b, extracted.steps[k]);
        const RootPoint d = Sub(a, b);
        if (std::llabs(d.x) > tolerance || std::llabs(d.y) > tolerance ||
            std::llabs(d.z) > tolerance || std::llabs(d.yaw) > tolerance)
            return Fail(error,
                        "root.parity",
                        "The clip leaves the reviewed path at tick " + std::to_string(k + 1) +
                            ": clip [" + std::to_string(b.x) + "," + std::to_string(b.y) + "," +
                            std::to_string(b.z) + "," + std::to_string(b.yaw) + "], reviewed [" +
                            std::to_string(a.x) + "," + std::to_string(a.y) + "," +
                            std::to_string(a.z) + "," + std::to_string(a.yaw) + "].");
    }
    return true;
}

bool ProposeRootStep(const RootPath& path,
                     RootCursor& cursor,
                     const RootPoint* target,
                     RootStep& out,
                     RootPathError& error) {
    const size_t n = path.steps.size();
    if (n == 0)
        return Fail(error, "root.finished", "The root path is empty.");
    if (cursor.pending)
        return Fail(error, "root.pending", "Settle the previous root step before proposing.");
    if (path.loop && target)
        return Fail(error, "root.warp", "A looping root path has no admitted end to warp toward.");
    if (cursor.tick >= n) {
        if (!path.loop)
            return Fail(error, "root.finished", "The root path has ended.");
        // Loop seam: the next cycle starts from where this one ended; nothing is added.
        cursor.tick = 0;
        cursor.nominal = {};
        ++cursor.cycles;
    }
    const RootStep nominal = path.steps[cursor.tick];
    RootStep step = nominal;
    if (target) {
        const RootPoint remaining = Sub(Sum(path.steps, n), cursor.nominal);
        const RootPoint planned{cursor.proposed.x + remaining.x,
                                cursor.proposed.y + remaining.y,
                                cursor.proposed.z + remaining.z,
                                cursor.proposed.yaw + remaining.yaw};
        const RootPoint wanted = Sub(*target, planned);
        const auto ticksLeft = static_cast<int64_t>(n - cursor.tick);
        int64_t c[3] = {wanted.x / ticksLeft, wanted.y / ticksLeft, wanted.z / ticksLeft};
        const auto nominalSq =
            static_cast<uint64_t>(int64_t(nominal.x) * nominal.x + int64_t(nominal.y) * nominal.y +
                                  int64_t(nominal.z) * nominal.z);
        const auto limit =
            static_cast<int64_t>(ISqrtFloor(nominalSq)) * kRootWarpLengthPercent / 100;
        const auto correctionSq = static_cast<uint64_t>(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        if (correctionSq > static_cast<uint64_t>(limit * limit)) {
            const auto length = static_cast<int64_t>(ISqrtCeil(correctionSq));
            for (auto& v : c)
                v = v * limit / length;
        }
        const int64_t yaw =
            std::clamp(wanted.yaw / ticksLeft, -kRootWarpYawUnits, kRootWarpYawUnits);
        step.x = static_cast<int32_t>(nominal.x + c[0]);
        step.y = static_cast<int32_t>(nominal.y + c[1]);
        step.z = static_cast<int32_t>(nominal.z + c[2]);
        step.yaw = static_cast<int32_t>(nominal.yaw + yaw);
    }
    cursor.nominal = Add(cursor.nominal, nominal);
    cursor.proposed = Add(cursor.proposed, step);
    ++cursor.tick;
    cursor.pending = true;
    cursor.last = step;
    out = step;
    return true;
}

bool SettleRootStep(RootCursor& cursor, const RootStep& achieved, RootPathError& error) {
    if (!cursor.pending)
        return Fail(error, "root.pending", "No root step is waiting to settle.");
    cursor.pending = false;
    cursor.achieved = Add(cursor.achieved, achieved);
    cursor.blocked = Add(cursor.blocked,
                         {cursor.last.x - achieved.x,
                          cursor.last.y - achieved.y,
                          cursor.last.z - achieved.z,
                          cursor.last.yaw - achieved.yaw});
    return true;
}

bool RootWarpWithinLimits(const RootStep& nominal, const RootStep& proposed) {
    const int64_t d[3] = {int64_t(proposed.x) - nominal.x,
                          int64_t(proposed.y) - nominal.y,
                          int64_t(proposed.z) - nominal.z};
    const int64_t n2 = int64_t(nominal.x) * nominal.x + int64_t(nominal.y) * nominal.y +
                       int64_t(nominal.z) * nominal.z;
    const int64_t d2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    // |d| <= 20% |n|  <=>  25 |d|^2 <= |n|^2
    return d2 * (100 / kRootWarpLengthPercent) * (100 / kRootWarpLengthPercent) <= n2 &&
           std::llabs(int64_t(proposed.yaw) - nominal.yaw) <= kRootWarpYawUnits;
}

std::string EncodeBakedRootPath(const BakedRootPath& baked) {
    Json steps = Json::array();
    for (const auto& s : baked.path.steps)
        steps.push_back(Json::array({s.x, s.y, s.z, s.yaw}));
    return Json{{"action_path", baked.path.actionPath},
                {"authority_sha256", baked.authoritySha256},
                {"clip", baked.clip},
                {"clip_sha256", baked.clipSha256},
                {"loop", baked.path.loop},
                {"schema", std::string(kRootPathSchema)},
                {"steps", steps},
                {"ticks", baked.path.steps.size()}}
        .dump();
}

bool ReadBakedRootPath(std::string_view bytes, BakedRootPath& out, RootPathError& error) {
    Json doc;
    try {
        doc = Json::parse(bytes.begin(), bytes.end());
    } catch (const Json::exception&) {
        return Fail(error, "root.baked", "The baked root path is not valid JSON.");
    }
    if (!ExactKeys(doc,
                   {"action_path",
                    "authority_sha256",
                    "clip",
                    "clip_sha256",
                    "loop",
                    "schema",
                    "steps",
                    "ticks"}))
        return Fail(error, "root.baked", "The baked root path has missing or unknown fields.");
    BakedRootPath baked;
    int64_t action = 0, ticks = 0;
    if (!doc["schema"].is_string() || doc["schema"].get<std::string>() != kRootPathSchema ||
        !IntIn(doc["action_path"], 1, std::numeric_limits<uint16_t>::max(), action) ||
        !IntIn(doc["ticks"], 1, kMaxRootPathTicks, ticks) || !doc["loop"].is_boolean() ||
        !doc["clip"].is_string() || !doc["clip_sha256"].is_string() ||
        !doc["authority_sha256"].is_string() || !doc["steps"].is_array())
        return Fail(error, "root.baked", "The baked root path has malformed fields.");
    baked.path.actionPath = static_cast<uint16_t>(action);
    baked.path.loop = doc["loop"].get<bool>();
    baked.clip = doc["clip"].get<std::string>();
    baked.clipSha256 = doc["clip_sha256"].get<std::string>();
    baked.authoritySha256 = doc["authority_sha256"].get<std::string>();
    if (!HexDigest(baked.authoritySha256) ||
        (baked.clip.empty() ? !baked.clipSha256.empty()
                            : !PortableName(baked.clip) || !HexDigest(baked.clipSha256)))
        return Fail(error, "root.baked", "The baked root path has a malformed clip or digest.");
    const auto& steps = doc["steps"];
    if (steps.size() != static_cast<size_t>(ticks))
        return Fail(error, "root.baked", "The baked root path step count differs from its ticks.");
    RootPoint at;
    for (const auto& s : steps) {
        int64_t v[4] = {};
        bool ok = s.is_array() && s.size() == 4;
        for (size_t c = 0; ok && c < 4; ++c)
            ok = IntIn(s[c], -2 * kMaxRootPathYaw, 2 * kMaxRootPathYaw, v[c]);
        if (!ok)
            return Fail(error, "root.baked", "A baked root step is malformed.");
        const RootStep step{static_cast<int32_t>(v[0]),
                            static_cast<int32_t>(v[1]),
                            static_cast<int32_t>(v[2]),
                            static_cast<int32_t>(v[3])};
        at = Add(at, step);
        if (!InRange(at))
            return Fail(error, "root.baked", "The baked root path leaves its range.");
        baked.path.steps.push_back(step);
    }
    if (baked.path.loop && at.yaw != 0)
        return Fail(error, "root.baked", "A baked loop does not end at its start heading.");
    if (EncodeBakedRootPath(baked) != bytes)
        return Fail(error, "root.baked", "The baked root path is not in canonical form.");
    out = std::move(baked);
    return true;
}

bool ParseRootPathSource(std::string_view json,
                         const std::vector<uint16_t>& rigActionPaths,
                         std::vector<RootPathSourceEntry>& out,
                         RootPathError& error) {
    Json doc;
    try {
        std::vector<std::set<std::string>> open;
        bool duplicate = false;
        const Json::parser_callback_t track = [&](int, Json::parse_event_t event, Json& parsed) {
            if (event == Json::parse_event_t::object_start)
                open.emplace_back();
            else if (event == Json::parse_event_t::object_end && !open.empty())
                open.pop_back();
            else if (event == Json::parse_event_t::key && !open.empty() &&
                     !open.back().insert(parsed.get<std::string>()).second)
                duplicate = true;
            return true;
        };
        doc = Json::parse(json.begin(), json.end(), track);
        if (duplicate)
            return Fail(error, "root.source", "The root path source repeats a key.");
    } catch (const Json::exception&) {
        return Fail(error, "root.source", "The root path source is not valid JSON.");
    }
    if (!ExactKeys(doc, {"paths", "schema"}) || !doc["schema"].is_string() ||
        doc["schema"].get<std::string>() != kRootSourceSchema || !doc["paths"].is_array() ||
        doc["paths"].empty() || doc["paths"].size() > kMaxRootPaths)
        return Fail(error,
                    "root.source",
                    "The root path source holds a schema and 1 to 16 paths, nothing else.");
    std::vector<RootPathSourceEntry> entries;
    std::set<uint16_t> actions;
    std::set<std::string> clips;
    for (const auto& p : doc["paths"]) {
        RootPathSourceEntry e;
        int64_t action = 0;
        if (!ExactKeys(p, {"action_path", "knots", "loop"}, {"clip"}) ||
            !IntIn(p["action_path"], 1, std::numeric_limits<uint16_t>::max(), action) ||
            !p["loop"].is_boolean() || (p.contains("clip") && !p["clip"].is_string()) ||
            !KnotsFrom(p["knots"], e.knots))
            return Fail(error, "root.source", "A root path entry has missing or malformed fields.");
        e.actionPath = static_cast<uint16_t>(action);
        e.loop = p["loop"].get<bool>();
        if (p.contains("clip")) {
            e.clip = p["clip"].get<std::string>();
            if (!PortableName(e.clip) || !clips.insert(e.clip).second)
                return Fail(error, "root.source", "Root path clips use distinct portable names.");
        }
        if (std::find(rigActionPaths.begin(), rigActionPaths.end(), e.actionPath) ==
            rigActionPaths.end())
            return Fail(error,
                        "root.action",
                        "Action path " + std::to_string(e.actionPath) +
                            " is not declared by the rig.");
        if (!actions.insert(e.actionPath).second)
            return Fail(error, "root.action", "Each action path has one root path.");
        entries.push_back(std::move(e));
    }
    out = std::move(entries);
    return true;
}

} // namespace luminumbra::body
