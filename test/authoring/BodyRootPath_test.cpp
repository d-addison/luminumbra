// Root-led action paths: loop seams, warp limits, dropped blocked distance and the importer bake.
//
// The expected paths are pinned integers derived by hand from the knots (see each comment), not
// recomputed with the code under test. Import cases run the asset processor on a generated biped
// rig; no producer asset is read.

#include "GeneratedBodyRigs.h"

#include "../support/UniqueTempPath.h"
#include "luminumbra_common/animation/BodyRootPath.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace {

namespace fs = std::filesystem;
namespace rigs = Luminumbra::TestRigs;
using luminumbra::animation::AnimClipAsset;
using luminumbra::animation::AnimInterpolation;
using luminumbra::animation::AnimTargetType;
using luminumbra::animation::AnimTrack;
using luminumbra::animation::HashJointName;
using luminumbra::animation::Lms2Joint;
using namespace luminumbra::body;

constexpr float kHalf = 0.70710678f;

// ---------------------------------------------------------------------------------------------
// In-memory skeleton: an armature helper rotated +90 degrees about Y with the hips below it, so
// model +Z (forward) is local -X of the hips and model +Y is local +Y.
// ---------------------------------------------------------------------------------------------

std::vector<Lms2Joint> Skeleton() {
    Lms2Joint armature;
    armature.nameHash = HashJointName("armature");
    armature.localRotation[1] = kHalf;
    armature.localRotation[3] = kHalf;
    Lms2Joint hips;
    hips.nameHash = HashJointName("hips");
    hips.parentIndex = 0;
    hips.localTranslation[1] = 0.95f;
    Lms2Joint head;
    head.nameHash = HashJointName("head");
    head.parentIndex = 1;
    head.localTranslation[1] = 0.7f;
    return {armature, hips, head};
}

AnimTrack Track(const char* joint,
                AnimTargetType type,
                std::vector<float> times,
                std::vector<float> values,
                AnimInterpolation interpolation = AnimInterpolation::Linear) {
    AnimTrack t;
    t.header.jointNameHash = HashJointName(joint);
    t.header.targetType = static_cast<uint32_t>(type);
    t.header.componentCount = type == AnimTargetType::Rotation ? 4 : 3;
    t.header.keyCount = static_cast<uint32_t>(times.size());
    t.interpolation = interpolation;
    t.times = std::move(times);
    t.values = std::move(values);
    return t;
}

AnimClipAsset Clip(float duration, std::vector<AnimTrack> tracks) {
    AnimClipAsset clip;
    clip.header.duration = duration;
    clip.header.trackCount = static_cast<uint32_t>(tracks.size());
    clip.tracks = std::move(tracks);
    return clip;
}

// Rotation about +X (0), +Y (1), or +Z (2) as a quaternion (x, y, z, w).
std::vector<float> AxisTurn(int axis, double degrees) {
    const double h = degrees * 3.14159265358979323846 / 360.0;
    std::vector<float> q{0.0f, 0.0f, 0.0f, static_cast<float>(std::cos(h))};
    q[static_cast<size_t>(axis)] = static_cast<float>(std::sin(h));
    return q;
}

// Yaw about +Y as a quaternion (x, y, z, w).
std::vector<float> Yaw(double degrees) {
    return AxisTurn(1, degrees);
}

std::vector<float> Concat(std::vector<float> a, const std::vector<float>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Vault: 0.5 s = 15 ticks, forward 1.2 m, up 0.45 m, yaw 30 degrees, all linear.
// Per tick: z 1200/15 = 80, y 450/15 = 30, yaw 30*256/15 = 512.
AnimClipAsset VaultClip() {
    return Clip(
        0.5f,
        {Track("hips", AnimTargetType::Translation, {0, 0.5f}, {0, 0.95f, 0, -1.2f, 1.4f, 0}),
         Track("hips", AnimTargetType::Rotation, {0, 0.5f}, Concat(Yaw(0), Yaw(30)))});
}

const std::vector<RootKnot> kVaultKnots = {{0, {}}, {15, {0, 450, 1200, 7680}}};
const RootStep kVaultStep{0, 30, 80, 512};

// Stride loop: 0.4 s = 12 ticks, forward 0.6 m per cycle, so 50 mm per tick.
AnimClipAsset StrideClip() {
    return Clip(
        0.4f,
        {Track("hips", AnimTargetType::Translation, {0, 0.4f}, {0, 0.95f, 0, -0.6f, 0.95f, 0})});
}

const std::vector<RootKnot> kStrideKnots = {{0, {}}, {12, {0, 0, 600, 0}}};

RootPath FromKnots(uint16_t id, bool loop, const std::vector<RootKnot>& knots) {
    RootPath path;
    RootPathError error;
    EXPECT_TRUE(RootPathFromKnots(id, loop, knots, path, error)) << error.rule << error.message;
    return path;
}

bool AllZero(const RootPath& path) {
    for (const auto& s : path.steps)
        if (!(s == RootStep{}))
            return false;
    return true;
}

} // namespace

// A loop repeats its steps exactly: the seam adds no cycle and skips no tick, and a clip loop, its
// stripped visual residual and the procedural knots agree.
TEST(BodyRootPathAndLod, Seams) {
    // 100 mm over 7 ticks rounds half away from zero: cumulative 14 29 43 57 71 86 100.
    const RootPath odd = FromKnots(3, true, {{0, {}}, {7, {0, 0, 100, 0}}});
    const std::array<int64_t, 7> cumulative{14, 29, 43, 57, 71, 86, 100};
    RootCursor cursor;
    for (uint32_t t = 1; t <= 21; ++t) {
        SCOPED_TRACE(t);
        RootStep step;
        RootPathError error;
        ASSERT_TRUE(ProposeRootStep(odd, cursor, nullptr, step, error)) << error.message;
        ASSERT_TRUE(SettleRootStep(cursor, step, error)) << error.message;
        const int64_t cycle = (t - 1) / 7, inCycle = (t - 1) % 7;
        const int64_t want = cycle * 100 + cumulative[inCycle];
        EXPECT_EQ(cursor.proposed, (RootPoint{0, 0, want, 0}));
        EXPECT_EQ(RootPathPoint(odd, t), cursor.proposed);
    }
    EXPECT_EQ(cursor.cycles, 2u);
    EXPECT_EQ(cursor.proposed, (RootPoint{0, 0, 300, 0}));
    EXPECT_EQ(cursor.blocked, RootPoint{});

    // A clip loop sampled at the fixed tick equals its procedural knots tick for tick, and three
    // unrolled cycles land at exactly three cycle lengths.
    const auto joints = Skeleton();
    RootPath extracted;
    RootPathError error;
    ASSERT_TRUE(ExtractRootPath(StrideClip(), joints, 1, true, extracted, error)) << error.message;
    const RootPath stride = FromKnots(3, true, kStrideKnots);
    extracted.actionPath = 3;
    EXPECT_EQ(extracted, stride);
    for (const auto& s : stride.steps)
        EXPECT_EQ(s, (RootStep{0, 0, 50, 0}));
    EXPECT_EQ(RootPathPoint(stride, 36), (RootPoint{0, 0, 1800, 0}));
    EXPECT_EQ(RootPathPoint(stride, 13), (RootPoint{0, 0, 650, 0}));

    // The one-shot vault: translation through the rotated armature, yaw unwrapped.
    RootPath vault;
    ASSERT_TRUE(ExtractRootPath(VaultClip(), joints, 1, false, vault, error)) << error.message;
    ASSERT_EQ(vault.steps.size(), 15u);
    for (const auto& s : vault.steps)
        EXPECT_EQ(s, kVaultStep);
    vault.actionPath = 1;
    EXPECT_TRUE(CompareRootPaths(FromKnots(1, false, kVaultKnots), vault, 0, error))
        << error.message;

    // Consumed deltas leave the visual track: no residual translation or yaw.
    for (auto clip : {VaultClip(), StrideClip()}) {
        ASSERT_TRUE(StripRootMotion(clip, joints, 1, error)) << error.message;
        for (const auto& track : clip.tracks)
            EXPECT_TRUE(luminumbra::animation::ValidateAnimTrack(track, clip.header.duration));
        RootPath residual;
        ASSERT_TRUE(ExtractRootPath(clip, joints, 1, false, residual, error)) << error.message;
        EXPECT_TRUE(AllZero(residual));
    }

    // A yaw past 180 degrees unwraps instead of folding back: 0 -> 170 -> 340 degrees.
    const auto turn = Clip(0.2f,
                           {Track("hips",
                                  AnimTargetType::Rotation,
                                  {0, 0.1f, 0.2f},
                                  Concat(Concat(Yaw(0), Yaw(170)), Yaw(340)))});
    RootPath spin;
    ASSERT_TRUE(ExtractRootPath(turn, joints, 1, false, spin, error)) << error.message;
    EXPECT_EQ(RootPathPoint(spin, 6).yaw, 340 * 256);
}

TEST(BodyRootPathAndLod, SeamsRefusals) {
    const auto joints = Skeleton();
    RootPath out;
    RootPathError error;
    // A loop must come back to its start heading.
    EXPECT_FALSE(RootPathFromKnots(3, true, {{0, {}}, {12, {0, 0, 600, 256}}}, out, error));
    EXPECT_EQ(error.rule, "root.loop");
    const auto turningLoop =
        Clip(0.4f, {Track("hips", AnimTargetType::Rotation, {0, 0.4f}, Concat(Yaw(0), Yaw(10)))});
    EXPECT_FALSE(ExtractRootPath(turningLoop, joints, 1, true, out, error));
    EXPECT_EQ(error.rule, "root.loop");
    // The root's ancestors stay still in a root-led clip.
    auto moved = StrideClip();
    moved.tracks.push_back(
        Track("armature", AnimTargetType::Translation, {0, 0.4f}, {0, 0, 0, 1, 0, 0}));
    EXPECT_FALSE(ExtractRootPath(moved, joints, 1, true, out, error));
    EXPECT_EQ(error.rule, "root.ancestor");
    // Whole ticks only, and no cubic root keys.
    EXPECT_FALSE(ExtractRootPath(Clip(0.41f, StrideClip().tracks), joints, 1, true, out, error));
    EXPECT_EQ(error.rule, "root.duration");
    auto cubic = Clip(0.4f,
                      {Track("hips",
                             AnimTargetType::Translation,
                             {0, 0.4f},
                             {0, 0, 0, 0, 0.95f, 0, 0, 0, 0, 0, 0, 0, -0.6f, 0.95f, 0, 0, 0, 0},
                             AnimInterpolation::CubicSpline)});
    EXPECT_FALSE(ExtractRootPath(cubic, joints, 1, true, out, error));
    EXPECT_EQ(error.rule, "root.interpolation");
    // Knots start at the origin on tick 0 and strictly increase.
    EXPECT_FALSE(RootPathFromKnots(1, false, {{0, {1, 0, 0, 0}}, {5, {}}}, out, error));
    EXPECT_EQ(error.rule, "root.knots");
    EXPECT_FALSE(RootPathFromKnots(1, false, {{0, {}}, {5, {}}, {5, {}}}, out, error));
    EXPECT_EQ(error.rule, "root.knots");
    // A clip one tick longer than the reviewed path is not parity.
    const RootPath vault = FromKnots(1, false, kVaultKnots);
    RootPath longer = vault;
    longer.steps.push_back({});
    EXPECT_FALSE(CompareRootPaths(vault, longer, kRootParityTolerance, error));
    EXPECT_EQ(error.rule, "root.parity");
    RootPath drift = vault;
    drift.steps[7].z += 2;
    EXPECT_FALSE(CompareRootPaths(vault, drift, kRootParityTolerance, error));
    EXPECT_EQ(error.rule, "root.parity");
}

// The warp moves toward the admitted target by at most 20% of the nominal step length and
// 5 degrees of yaw per tick, and never further.
TEST(BodyRootPathAndLod, SeamsWarpLimits) {
    const RootPath vault = FromKnots(1, false, kVaultKnots);
    const auto run = [&](const RootPoint& target, std::vector<RootStep>& steps) {
        RootCursor cursor;
        for (size_t k = 0; k < vault.steps.size(); ++k) {
            RootStep step;
            RootPathError error;
            EXPECT_TRUE(ProposeRootStep(vault, cursor, &target, step, error)) << error.message;
            EXPECT_TRUE(SettleRootStep(cursor, step, error));
            EXPECT_TRUE(RootWarpWithinLimits(vault.steps[k], step)) << k;
            steps.push_back(step);
        }
        RootStep extra;
        RootPathError error;
        EXPECT_FALSE(ProposeRootStep(vault, cursor, &target, extra, error));
        EXPECT_EQ(error.rule, "root.finished");
        return cursor.proposed;
    };
    // Overshoot: 800 mm and 20000 yaw units beyond the nominal end. The nominal step length is
    // isqrt(30^2 + 80^2) = 85 mm, so the warp is at most 85 * 20 / 100 = 17 mm and 1280 yaw units.
    std::vector<RootStep> steps;
    EXPECT_EQ(run({0, 450, 2000, 27680}, steps), (RootPoint{0, 450, 1455, 26880}));
    for (const auto& s : steps)
        EXPECT_EQ(s, (RootStep{0, 30, 97, 1792}));
    // Behind: the clamp holds in the other direction too.
    steps.clear();
    EXPECT_EQ(run({0, 450, 600, 7680}, steps), (RootPoint{0, 450, 945, 7680}));
    for (const auto& s : steps)
        EXPECT_EQ(s, (RootStep{0, 30, 63, 512}));
    // A reachable target is met exactly: 30 mm over 15 ticks is 2 mm per tick.
    steps.clear();
    EXPECT_EQ(run({0, 450, 1230, 7680}, steps), (RootPoint{0, 450, 1230, 7680}));
    for (const auto& s : steps)
        EXPECT_EQ(s, (RootStep{0, 30, 82, 512}));

    EXPECT_FALSE(RootWarpWithinLimits(kVaultStep, {0, 30, 98, 512}));  // 18 mm > 17 mm
    EXPECT_FALSE(RootWarpWithinLimits(kVaultStep, {0, 30, 80, 1793})); // 1281 units > 5 degrees
    EXPECT_TRUE(RootWarpWithinLimits(kVaultStep, {0, 30, 97, -768}));

    // A loop has no admitted end to warp toward.
    const RootPath stride = FromKnots(3, true, kStrideKnots);
    RootCursor cursor;
    RootStep step;
    RootPathError error;
    const RootPoint target{};
    EXPECT_FALSE(ProposeRootStep(stride, cursor, &target, step, error));
    EXPECT_EQ(error.rule, "root.warp");
}

// Blocked distance is dropped: later proposals are exactly those of an unblocked run.
TEST(BodyRootPathAndLod, SeamsNoDebt) {
    const RootPath vault = FromKnots(1, false, kVaultKnots);
    const RootPoint end = RootPathPoint(vault, 15);
    const auto run = [&](bool blocked, RootCursor& cursor) {
        std::vector<RootStep> proposals;
        for (size_t k = 0; k < vault.steps.size(); ++k) {
            RootStep step;
            RootPathError error;
            EXPECT_TRUE(ProposeRootStep(vault, cursor, &end, step, error)) << error.message;
            RootStep achieved = step;
            if (blocked && k == 3)
                achieved = {};
            if (blocked && k == 4)
                achieved = {0, 15, 40, 512};
            EXPECT_TRUE(SettleRootStep(cursor, achieved, error));
            proposals.push_back(step);
        }
        return proposals;
    };
    RootCursor free, clipped;
    const auto a = run(false, free);
    const auto b = run(true, clipped);
    EXPECT_EQ(a, b);
    EXPECT_EQ(a, vault.steps);
    EXPECT_EQ(clipped.proposed, end);
    EXPECT_EQ(clipped.blocked, (RootPoint{0, 45, 120, 512}));
    EXPECT_EQ(clipped.achieved, (RootPoint{0, 405, 1080, 7168}));
    EXPECT_EQ(free.blocked, RootPoint{});

    // A proposal must settle before the next one.
    RootCursor cursor;
    RootStep step;
    RootPathError error;
    ASSERT_TRUE(ProposeRootStep(vault, cursor, nullptr, step, error));
    EXPECT_FALSE(ProposeRootStep(vault, cursor, nullptr, step, error));
    EXPECT_EQ(error.rule, "root.pending");
}

// ---------------------------------------------------------------------------------------------
// Importer: a generated biped with a root-led vault, a looping stride, a procedural lunge and an
// idle clip that is not root-led.
// ---------------------------------------------------------------------------------------------
namespace {

class TempDir {
public:
    TempDir()
        : path_(Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_root_path_")) {}
    ~TempDir() {
        std::error_code ignore;
        fs::remove_all(path_, ignore);
    }
    const fs::path& path() const {
        return path_;
    }

private:
    fs::path path_;
};

struct GltfClip {
    std::string name;
    std::vector<float> times, translation, rotation;
};

template<typename T>
std::pair<size_t, size_t> Append(std::vector<unsigned char>& buffer, const std::vector<T>& values) {
    while (buffer.size() % 4)
        buffer.push_back(0);
    const size_t offset = buffer.size();
    buffer.resize(offset + values.size() * sizeof(T));
    std::memcpy(buffer.data() + offset, values.data(), values.size() * sizeof(T));
    return {offset, values.size() * sizeof(T)};
}

std::string Base64(const std::vector<unsigned char>& bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i], b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0,
                       b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kAlphabet[v & 63] : '=';
    }
    return out;
}

// Node 2 of every generated plan is the root role ("hips" for the biped).
void WriteRig(const fs::path& path, const rigs::Generated& g, const std::vector<GltfClip>& clips) {
    std::vector<unsigned char> buffer;
    std::vector<std::pair<size_t, size_t>> views;
    views.push_back(Append(buffer, std::vector<float>{0, 0, 0, 1, 0, 0, 0, 1, 0}));
    views.push_back(Append(buffer, std::vector<float>{0, 0, 1, 0, 0, 1, 0, 0, 1}));
    views.push_back(Append(buffer, std::vector<float>{0, 0, 1, 0, 0, 1}));
    views.push_back(Append(buffer, std::vector<uint8_t>{0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0}));
    views.push_back(Append(buffer, std::vector<float>{1, 0, 0, 0, 0.5f, 0.5f, 0, 0, 1, 0, 0, 0}));
    views.push_back(Append(buffer, std::vector<uint16_t>{0, 1, 2}));
    views.push_back(Append(buffer, g.inverseBind));
    std::ostringstream accessors, animations;
    accessors
        << R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
        << R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)"
        << R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},)"
        << R"({"bufferView":3,"componentType":5121,"count":3,"type":"VEC4"},)"
        << R"({"bufferView":4,"componentType":5126,"count":3,"type":"VEC4"},)"
        << R"({"bufferView":5,"componentType":5123,"count":3,"type":"SCALAR"},)"
        << R"({"bufferView":6,"componentType":5126,"count":)" << g.inverseBind.size() / 16
        << R"(,"type":"MAT4"})";
    size_t accessor = 7;
    for (size_t c = 0; c < clips.size(); ++c) {
        const auto& clip = clips[c];
        const size_t times = accessor++;
        views.push_back(Append(buffer, clip.times));
        accessors << ",{\"bufferView\":" << views.size() - 1
                  << ",\"componentType\":5126,\"type\":\"SCALAR\",\"count\":" << clip.times.size()
                  << "}";
        std::ostringstream samplers, channels;
        size_t sampler = 0;
        for (const auto& [values, kind, type] :
             {std::tuple{&clip.translation, "translation", "VEC3"},
              std::tuple{&clip.rotation, "rotation", "VEC4"}}) {
            if (values->empty())
                continue;
            views.push_back(Append(buffer, *values));
            accessors << ",{\"bufferView\":" << views.size() - 1
                      << ",\"componentType\":5126,\"type\":\"" << type
                      << "\",\"count\":" << clip.times.size() << "}";
            samplers << (sampler ? "," : "") << "{\"input\":" << times
                     << ",\"output\":" << accessor++ << ",\"interpolation\":\"LINEAR\"}";
            channels << (sampler ? "," : "") << "{\"sampler\":" << sampler
                     << ",\"target\":{\"node\":2,\"path\":\"" << kind << "\"}}";
            ++sampler;
        }
        animations << (c ? "," : "") << "{\"name\":\"" << clip.name << "\",\"samplers\":["
                   << samplers.str() << "],\"channels\":[" << channels.str() << "]}";
    }
    std::ostringstream gltf;
    gltf << R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":)" << buffer.size()
         << R"(,"uri":"data:application/octet-stream;base64,)" << Base64(buffer)
         << R"("}],"bufferViews":[)";
    for (size_t i = 0; i < views.size(); ++i)
        gltf << (i ? "," : "") << "{\"buffer\":0,\"byteOffset\":" << views[i].first
             << ",\"byteLength\":" << views[i].second << "}";
    gltf
        << "],\"accessors\":[" << accessors.str() << "],"
        << R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2,"JOINTS_0":3,"WEIGHTS_0":4},"indices":5}]}],)"
        << "\"skins\":[{\"joints\":" << g.skinJoints << ",\"inverseBindMatrices\":6}],"
        << "\"animations\":[" << animations.str() << "],\"nodes\":" << g.nodes
        << ",\"scenes\":[{\"nodes\":" << g.sceneNodes << "}],\"scene\":0}";
    std::ofstream(path, std::ios::binary) << gltf.str();
}

std::vector<GltfClip> BipedClips() {
    // Hips local space is the armature rotated +90 degrees about Y: model forward z is local -x.
    return {{"vault", {0, 0.5f}, {0, 0.95f, 0, -1.2f, 1.4f, 0}, Concat(Yaw(0), Yaw(30))},
            {"stride", {0, 0.4f}, {0, 0.95f, 0, -0.6f, 0.95f, 0}, {}},
            {"idle", {0, 1}, {0, 0.95f, 0, 0, 1.0f, 0}, {}}};
}

const char* const kSource =
    R"([)"
    R"({"action_path":1,"clip":"vault","loop":false,"knots":[[0,0,0,0,0],[15,0,450,1200,7680]]},)"
    R"({"action_path":2,"loop":false,"knots":[[0,0,0,0,0],[6,0,0,300,0],[12,0,0,900,0]]},)"
    R"({"action_path":3,"clip":"stride","loop":true,"knots":[[0,0,0,0,0],[12,0,0,600,0]]}])";

rigs::Generated Biped() {
    auto g = rigs::GenerateBiped();
    const std::string from = "\"action_paths\":[1,2]";
    g.authored.replace(g.authored.find(from), from.size(), "\"action_paths\":[1,2,3]");
    return g;
}

void WriteText(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

std::string ReadText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

struct Run {
    bool ok = false;
    std::string errors;
};

Run Import(const fs::path& dir,
           const std::string& source,
           bool withRig = true,
           const std::vector<GltfClip>& clips = BipedClips()) {
    const auto g = Biped();
    WriteRig(dir / "rig.gltf", g, clips);
    if (withRig)
        WriteText(dir / "rig.body_rig_source.json",
                  g.authored.substr(0, g.authored.size() - 1) + R"(,"root_paths":)" + source + "}");
    else
        WriteText(dir / "rig.body_root_source.json",
                  R"({"schema":"luminumbra.body_root_source.v1","paths":)" + source + "}");
    Run run;
    testing::internal::CaptureStderr();
    run.ok = process_gltf_checked((dir / "rig.gltf").string(), (dir / "rig.lmesh").string());
    run.errors = testing::internal::GetCapturedStderr();
    return run;
}

std::map<std::string, std::string> Outputs(const fs::path& dir) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::directory_iterator(dir))
        files[entry.path().filename().string()] = ReadText(entry.path());
    return files;
}

BakedRootPath LoadBaked(const fs::path& path) {
    BakedRootPath baked;
    RootPathError error;
    EXPECT_TRUE(ReadBakedRootPath(ReadText(path), baked, error)) << error.message;
    return baked;
}

std::vector<Lms2Joint> MeshJoints(const fs::path& dir) {
    luminumbra::animation::SkinnedMeshAsset mesh;
    EXPECT_TRUE(luminumbra::animation::LoadSkinnedMeshAsset((dir / "rig.lmesh").string(), mesh));
    return mesh.joints;
}

uint32_t RootJoint(const fs::path& dir) {
    RigCompanion companion;
    RigError error;
    EXPECT_TRUE(ReadRigCompanion(ReadText(dir / "rig.body_rig.json"), companion, error));
    for (const auto& b : companion.visual->bindings)
        if (b.role == 0)
            return b.joint;
    ADD_FAILURE() << "no root binding";
    return 0;
}

} // namespace

TEST(BodyRootPathAndLod, SeamsImportBakesAndStrips) {
    const TempDir temp;
    const auto run = Import(temp.path(), kSource);
    ASSERT_TRUE(run.ok) << run.errors;
    const auto& dir = temp.path();
    RigGeneration generation;
    RigError rigError;
    ASSERT_TRUE(VerifyRigGeneration(dir / "rig.body_rig.manifest.json", generation, rigError))
        << rigError.message;

    // Authority comes from the knots, whether or not a clip carries the motion.
    const auto vault = LoadBaked(dir / "rig.root_path_1.json");
    const auto lunge = LoadBaked(dir / "rig.root_path_2.json");
    const auto stride = LoadBaked(dir / "rig.root_path_3.json");
    EXPECT_EQ(vault.path, FromKnots(1, false, kVaultKnots));
    EXPECT_EQ(stride.path, FromKnots(3, true, kStrideKnots));
    // Lunge: 50 mm per tick for 6 ticks, then 100 mm per tick for 6 ticks.
    ASSERT_EQ(lunge.path.steps.size(), 12u);
    for (size_t k = 0; k < 12; ++k)
        EXPECT_EQ(lunge.path.steps[k], (RootStep{0, 0, k < 6 ? 50 : 100, 0})) << k;
    EXPECT_EQ(vault.clip, "vault");
    EXPECT_EQ(lunge.clip, "");
    EXPECT_EQ(lunge.clipSha256, "");
    for (const auto* baked : {&vault, &lunge, &stride})
        EXPECT_EQ(baked->authoritySha256, generation.companion.authoritySha256);
    EXPECT_EQ(vault.clipSha256, Sha256Hex(ReadText(dir / "rig.vault.lanim")));
    EXPECT_EQ(stride.clipSha256, Sha256Hex(ReadText(dir / "rig.stride.lanim")));

    // Published root-led clips carry no root motion; the idle clip is untouched.
    const auto joints = MeshJoints(dir);
    const uint32_t root = RootJoint(dir);
    for (const auto& [name, loop] : {std::pair{"vault", false}, std::pair{"stride", true}}) {
        AnimClipAsset clip;
        ASSERT_TRUE(luminumbra::animation::LoadAnimClipAsset(
            (dir / ("rig." + std::string(name) + ".lanim")).string(), clip));
        RootPath residual;
        RootPathError error;
        ASSERT_TRUE(ExtractRootPath(clip, joints, root, loop, residual, error)) << error.message;
        EXPECT_TRUE(AllZero(residual)) << name;
    }
    AnimClipAsset idle;
    ASSERT_TRUE(luminumbra::animation::LoadAnimClipAsset((dir / "rig.idle.lanim").string(), idle));
    RootPath idlePath;
    RootPathError error;
    ASSERT_TRUE(ExtractRootPath(idle, joints, root, false, idlePath, error)) << error.message;
    EXPECT_EQ(RootPathPoint(idlePath, 30), (RootPoint{0, 50, 0, 0}));

    // Missing clip and procedural fallback agree: the vault without its clip bakes the same steps.
    std::string procedural = kSource;
    const std::string named = R"("clip":"vault",)";
    procedural.erase(procedural.find(named), named.size());
    const TempDir other;
    ASSERT_TRUE(Import(other.path(), procedural).ok);
    const auto fallback = LoadBaked(other.path() / "rig.root_path_1.json");
    EXPECT_EQ(fallback.path, vault.path);
    EXPECT_EQ(fallback.clipSha256, "");

    // Deterministic: a second import produces the same bytes for every file.
    const TempDir again;
    ASSERT_TRUE(Import(again.path(), kSource).ok);
    EXPECT_EQ(Outputs(again.path()), Outputs(dir));

    // A validly encoded replacement with an updated file digest must still
    // reference the actual stripped clip from this generation.
    const auto manifest = dir / "rig.body_rig.manifest.json";
    auto listing = ReadText(manifest);
    auto rebound = vault;
    rebound.clipSha256 = stride.clipSha256;
    const auto oldDigest = Sha256Hex(EncodeBakedRootPath(vault));
    const auto changed = EncodeBakedRootPath(rebound);
    const auto at = listing.find(oldDigest);
    ASSERT_NE(at, std::string::npos);
    listing.replace(at, oldDigest.size(), Sha256Hex(changed));
    WriteText(dir / "rig.root_path_1.json", changed);
    WriteText(manifest, listing);
    EXPECT_FALSE(VerifyRigGeneration(manifest, generation, rigError));
    EXPECT_EQ(rigError.rule, "root.baked");
}

TEST(BodyRootPathAndLod, SeamsImportRefusesBeforePublishing) {
    const TempDir temp;
    ASSERT_TRUE(Import(temp.path(), kSource).ok);
    const auto published = Outputs(temp.path());
    const auto expectRefused = [&](const std::string& source, const char* rule) {
        SCOPED_TRACE(rule);
        const auto run = Import(temp.path(), source);
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find(std::string("Error [") + rule + "]"), std::string::npos)
            << run.errors;
        auto now = Outputs(temp.path());
        now["rig.body_rig_source.json"] = published.at("rig.body_rig_source.json");
        EXPECT_EQ(now, published);
    };
    const auto edit = [](std::string text, const std::string& from, const std::string& to) {
        text.replace(text.find(from), from.size(), to);
        return text;
    };
    expectRefused(edit(kSource, "[15,0,450,1200,7680]", "[15,0,450,1300,7680]"), "root.parity");
    expectRefused(edit(kSource, "[15,0,450,1200,7680]", "[15,0,450,1200,8192]"), "root.parity");
    expectRefused(edit(kSource, "\"action_path\":2", "\"action_path\":4"), "root.action");
    expectRefused(edit(kSource, "\"action_path\":2", "\"action_path\":1"), "root.action");
    expectRefused(edit(kSource, "\"clip\":\"stride\"", "\"clip\":\"strider\""), "root.clip");
    expectRefused(edit(kSource, "[12,0,0,600,0]", "[12,0,0,600,256]"), "root.loop");
    expectRefused(
        edit(kSource, "\"loop\":false,\"knots\"", "\"loop\":false,\"loop\":false,\"knots\""),
        "rig.json");
    expectRefused(edit(kSource, "\"loop\":false,\"knots\"", "\"loop\":false,\"speed\":1,\"knots\""),
                  "root.source");

    // Neither a standalone nor a second legacy definition may be ignored.
    const TempDir bare;
    const auto run = Import(bare.path(), kSource, false);
    EXPECT_FALSE(run.ok);
    EXPECT_NE(run.errors.find("Error [root.source]"), std::string::npos) << run.errors;
    EXPECT_FALSE(fs::exists(bare.path() / "rig.lmesh"));
    const auto mixed = Import(bare.path(), kSource);
    EXPECT_FALSE(mixed.ok);
    EXPECT_NE(mixed.errors.find("Error [root.source]"), std::string::npos) << mixed.errors;
    EXPECT_FALSE(fs::exists(bare.path() / "rig.lmesh"));

    // Baked readback is strict: canonical bytes, known fields, bound digests.
    const std::string bytes = published.at("rig.root_path_1.json");
    BakedRootPath baked;
    RootPathError error;
    ASSERT_TRUE(ReadBakedRootPath(bytes, baked, error));
    EXPECT_EQ(EncodeBakedRootPath(baked), bytes);
    for (const auto& broken : {edit(bytes, "{", "{ "),
                               edit(bytes, "\"ticks\":15", "\"ticks\":14"),
                               edit(bytes, "\"clip\":\"vault\"", "\"clip\":\"\""),
                               edit(bytes, "{", "{\"extra\":1,"),
                               edit(bytes, "[0,30,80,512]", "[0,30,80.5,512]")}) {
        EXPECT_FALSE(ReadBakedRootPath(broken, baked, error)) << broken;
        EXPECT_EQ(error.rule, "root.baked");
    }
}

// Generated biped sources for the palette and kit tests, which stay clear of the generated rig
// header: one 10 degree hips yaw clip per name, plus the authored rig source.
namespace Luminumbra::BodyKitFixture {

void WriteActionSources(const std::filesystem::path& dir, bool helper) {
    rigs::Options options;
    options.extraHelper = helper;
    const auto rig = rigs::GenerateBiped(options);
    std::vector<GltfClip> clips;
    for (const auto* name : {"idle", "walk", "jog", "run", "crouch", "crouch_walk"}) {
        clips.push_back({name, {0, 1}, {}, Concat(Yaw(0), Yaw(10))});
    }
    for (const bool animated : {false, true}) {
        GltfClip swing;
        swing.name = animated ? "expressive" : "swing";
        for (int i = 0; i <= 60; ++i) {
            const float time = static_cast<float>(i) / 60.0f;
            swing.times.push_back(time);
            swing.translation.insert(swing.translation.end(), {time, 0.95f, 0.0f});
            const auto rotation = Yaw(animated && i < 30 ? time * time * 240 : time * 120);
            swing.rotation.insert(swing.rotation.end(), rotation.begin(), rotation.end());
        }
        clips.push_back(std::move(swing));
    }
    clips.push_back({"return", {0, 1}, {}, Concat(Yaw(-60), Yaw(0))});
    WriteRig(dir / "rig.gltf", rig, clips);
    WriteText(dir / "rig.body_rig_source.json", rig.authored);
}

void WriteTiltedActionSources(const std::filesystem::path& dir, int axis) {
    const auto rig = rigs::GenerateBiped();
    std::vector<GltfClip> clips;
    for (const auto* name : {"idle", "walk", "jog", "run", "crouch", "crouch_walk"}) {
        clips.push_back({name, {0, 1}, {}, Concat(Yaw(0), Yaw(10))});
    }
    for (const bool animated : {false, true}) {
        GltfClip swing;
        swing.name = animated ? "expressive" : "swing";
        for (int i = 0; i <= 60; ++i) {
            const float time = static_cast<float>(i) / 60.0f;
            swing.times.push_back(time);
            swing.translation.insert(swing.translation.end(), {time, 0.95f, 0.0f});
            // At time = 0.4, pelvis tilts 30 degrees; at hit time = 0.5, both styles match at 37.5
            // degrees.
            const auto rotation =
                AxisTurn(axis, animated && i < 30 ? time * time * 150.0 : time * 75.0);
            swing.rotation.insert(swing.rotation.end(), rotation.begin(), rotation.end());
        }
        clips.push_back(std::move(swing));
    }
    clips.push_back({"return", {0, 1}, {}, Concat(AxisTurn(axis, -30.0), AxisTurn(axis, 0.0))});
    WriteRig(dir / "rig.gltf", rig, clips);
    WriteText(dir / "rig.body_rig_source.json", rig.authored);
}

void WriteBipedSources(const std::filesystem::path& dir, const std::vector<std::string>& clips) {
    const auto g = rigs::GenerateBiped();
    std::vector<GltfClip> written;
    written.reserve(clips.size());
    for (const auto& name : clips)
        written.push_back({name, {0, 1}, {}, {0, 0, 0, 1, 0, 0.0871557f, 0, 0.9961947f}});
    WriteRig(dir / "rig.gltf", g, written);
    WriteText(
        dir / "rig.body_rig_source.json",
        g.authored.substr(0, g.authored.size() - 1) +
            R"(,"root_paths":[{"action_path":2,"loop":false,"knots":[[0,0,0,0,0],[2,0,0,120,0]]}]})");
}

} // namespace Luminumbra::BodyKitFixture
