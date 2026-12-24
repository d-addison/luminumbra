// The creature delivery gate (tools/assets/validate_creature.py) samples clips in
// Python from the glTF. The runtime plays the compiled .lmesh and .lanim. Both
// must put every joint in the same place, or the gate measures feet the game does
// not draw. The reference file is the gate's output; its Python test keeps it
// current (#2257).

#include <array>
#include <cstddef>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

namespace {

using namespace luminumbra::animation;

const std::string kSource = CREATURE_POSE_SOURCE_DIR;

nlohmann::json Reference() {
    std::ifstream in(kSource + "/test/fixtures/creatures/grovestrider_pose.json");
    return nlohmann::json::parse(in);
}

TEST(CreaturePoseParity, CompiledClipsMatchTheGate) {
    const std::string stem = kSource + "/data/models/creatures/grovestrider/grovestrider";
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(stem + ".lmesh", mesh));
    const Skeleton skeleton = BuildSkeleton(mesh);
    const auto reference = Reference();
    const auto& names = reference.at("joints");
    ASSERT_EQ(skeleton.joints.size(), names.size());
    ASSERT_EQ(reference.at("clips").size(), 2u);

    for (const auto& [clipName, samples] : reference.at("clips").items()) {
        AnimClipAsset asset;
        ASSERT_TRUE(LoadAnimClipAsset(stem + "." + clipName + ".lanim", asset)) << clipName;
        const AnimationClip clip = BuildClip(asset);
        ASSERT_FALSE(samples.empty());
        for (const auto& sample : samples) {
            const float time = sample.at("time").get<float>();
            std::vector<float> palette;
            ComputeJointPalette(skeleton, SamplePose(skeleton, clip, time), palette);
            for (std::size_t j = 0; j < names.size(); ++j) {
                const auto hash = HashJointName(names[j].get<std::string>());
                std::size_t runtime = 0;
                while (runtime < skeleton.joints.size() &&
                       skeleton.joints[runtime].nameHash != hash) {
                    ++runtime;
                }
                ASSERT_LT(runtime, skeleton.joints.size()) << names[j];
                const auto& expected = sample.at("palette").at(j);
                for (std::size_t k = 0; k < 16; ++k) {
                    ASSERT_NEAR(palette[runtime * 16 + k], expected.at(k).get<float>(), 1e-4f)
                        << clipName << " t=" << time << " " << names[j] << " [" << k << "]";
                }
            }
        }
    }
}

// The fixture's keys are too close together to tell nlerp from slerp, so a wide
// arc checks that both sides interpolate LINEAR rotation the same way.
TEST(CreaturePoseParity, LinearRotationMatchesTheGate) {
    const auto probe = Reference().at("slerp_probe");
    Skeleton skeleton;
    skeleton.joints.resize(1);
    skeleton.joints[0].nameHash = 1;
    ClipTrack track;
    track.jointNameHash = 1;
    track.targetType = AnimTargetType::Rotation;
    track.componentCount = 4;
    track.interpolation = AnimInterpolation::Linear;
    track.times = {0.0f, 1.0f};
    for (const char* key : {"from", "to"}) {
        for (const auto& value : probe.at(key)) {
            track.values.push_back(value.get<float>());
        }
    }
    const AnimationClip clip{1.0f, {track}};
    const Pose pose = SamplePose(skeleton, clip, probe.at("u").get<float>());
    for (std::size_t c = 0; c < 4; ++c) {
        EXPECT_NEAR(
            pose.joints[0].rotation[c], probe.at("rotation").at(c).get<float>(), 1e-4f)
            << c;
    }
}

} // namespace
