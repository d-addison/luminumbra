#include "../support/AllocationScope.h"
#include "luminumbra_client/rendering/cloth/ClothPresentation.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/JobSystem.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>

namespace {
using namespace Luminumbra::Rendering::Cloth;
namespace anim = luminumbra::animation;
using Json = nlohmann::json;

std::filesystem::path PanelPath() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/cloth-panel.json";
}

TEST(ClothAsset, LoadsOpenPanelAndSelectsExclusiveRanges) {
    std::string error;
    const auto asset = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(asset) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(asset->data().points.size(), 4u);
    EXPECT_EQ(asset->data().capsules.front().joint_b, "tip");
    ASSERT_NE(asset->level(0), nullptr);
    ASSERT_NE(asset->level(8), nullptr);
    EXPECT_TRUE(asset->level(0)->detail);
    EXPECT_FALSE(asset->level(8)->detail);
    EXPECT_EQ(asset->level(24), nullptr);
    EXPECT_EQ(asset->level(-1), nullptr);
}

TEST(ClothAsset, RejectsMalformedCountsGeometryAndNumbersWithReasons) {
    std::string text, error;
    ASSERT_TRUE(Luminumbra::Filesystem::capture_content_paths().read_file(PanelPath(), text, 4096));
    ASSERT_TRUE(Asset::Decode(text, error)) << error;
    const auto refuse = [&](const std::string& bytes) {
        error.clear();
        EXPECT_FALSE(Asset::Decode(bytes, error));
        EXPECT_FALSE(error.empty());
    };
    refuse(text.substr(0, text.size() / 2));
    refuse(text + "[]");
    refuse(text + '\0');
    refuse(std::string(8 * 1024 * 1024 + 1, ' '));
    refuse(R"({"version":1,)" + text.substr(1));
    refuse(std::string(20000, '[') + std::string(20000, ']'));
    const auto base = Json::parse(text);
    const auto change = [&](const char* path, const Json& value) {
        SCOPED_TRACE(path);
        auto candidate = base;
        candidate[Json::json_pointer(path)] = value;
        refuse(candidate.dump());
    };
    change("/version", 2);
    change("/extra", true);
    change("/vertices", 4);
    change("/vertices", 1'000'001);
    change("/points", Json::array());
    change("/points/0", {0, 0});
    change("/points/0/3", -1);
    change("/points/0/4", 5);
    change("/points/0/0", std::numeric_limits<float>::quiet_NaN());
    change("/points/1", base.at("points").at(0));
    change("/edges/0/0", -1);
    change("/edges/0/1", 1.5);
    change("/edges/0/0", 4'294'967'296ull);
    change("/edges/0/1", 4);
    change("/shears/0/0", 4);
    change("/tethers", {{1, 1}});
    change("/bends", {{0, 1, 4}});
    change("/triangles/0", {0, 1, 0});
    change("/pins/1/0", 0);
    change("/pins/0/1", 1.1);
    change("/bindings/0/0", 3);
    change("/bindings/0/2", 9);
    change("/bindings/0/4", 0.75);
    change("/capsules/0/0", "");
    change("/capsules/0/8", 0);
    change("/limits/teleport", 0);
    change("/levels/0/1", 0);
    change("/levels/0/2", 9);
    change("/levels/1/0", 8);
    change("/material/weight", 0);
    change("/material/bend", "NaN");
    change("/material/damping", -1);
    change("/material/air_drag", 1e100);
    auto too_many = base;
    for (int i = 0; i < 32; ++i)
        too_many["capsules"].push_back(base.at("capsules").front());
    refuse(too_many.dump());
    const auto offset = text.find("0.0015");
    ASSERT_NE(offset, std::string::npos);
    refuse(std::string(text).replace(offset, 6, "NaN"));
    refuse(std::string(text).replace(offset, 6, "1e999"));

    const auto panel = Asset::Decode(text, error);
    ASSERT_TRUE(panel) << error;
    auto data = panel->data();
    data.material.wetness_factor = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(Asset::Create(data, error));
    EXPECT_FALSE(error.empty());
    data = panel->data();
    data.points.front().rest.z = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(Asset::Create(data, error));
    EXPECT_FALSE(error.empty());
}

anim::SkinnedMeshAsset PanelMesh(const Pattern& data) {
    anim::SkinnedMeshAsset mesh;
    mesh.vertices.resize(data.vertices);
    mesh.joints.resize(2);
    mesh.joints[0].nameHash = anim::HashJointName("mount");
    mesh.joints[1].nameHash = anim::HashJointName("tip");
    mesh.joints[1].parentIndex = 0;
    // Recover a non-identity bind translation before applying the skin palette.
    mesh.joints[0].inverseBind[14] = -0.05f;
    mesh.joints[1].inverseBind[12] = -1;
    mesh.joints[1].inverseBind[14] = -0.05f;
    for (const auto& v : data.points) {
        auto& vertex = mesh.vertices[v.vertex];
        vertex.pos[0] = v.rest.x;
        vertex.pos[1] = v.rest.y;
        vertex.pos[2] = v.rest.z;
        vertex.weights[0] = 255;
        vertex.norm[2] = 1;
    }
    mesh.vertices.back().weights[0] = 255;
    mesh.vertices.back().norm[2] = 1;
    mesh.morphTargets.resize(1);
    mesh.morphTargets.front().name[0] = 'z';
    mesh.morphDeltas.resize(data.vertices);
    mesh.morphDeltas[3].position[2] = -0.25f;
    return mesh;
}

TEST(ClothAsset, BindingRejectsMissingAndAmbiguousJointsOrInvalidVertexStreams) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    auto mesh = PanelMesh(panel->data());
    ASSERT_TRUE(BindSkin(panel, mesh, error)) << error;
    mesh.joints[1].nameHash = mesh.joints[0].nameHash;
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    EXPECT_FALSE(error.empty());
    mesh.joints[1].nameHash = anim::HashJointName("other");
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    mesh = PanelMesh(panel->data());
    mesh.vertices[1].joints[0] = 2;
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    mesh.vertices[1].joints[0] = 0;
    mesh.morphDeltas.pop_back();
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    mesh.vertices.clear();
    EXPECT_FALSE(BindSkin(panel, mesh, error));
}

TEST(ClothPresentation, SharedViewOutputUsesMorphPaletteAndNamedContacts) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
    ASSERT_TRUE(skin) << error;
    Presentation cloth;
    const auto slot = cloth.add(skin);
    std::array<SkinFrame, 1> frames{};
    ASSERT_TRUE(cloth.advance({}, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Skinned);
    EXPECT_TRUE(cloth.output(slot).deltas.empty());
    constexpr Settings enabled{true};
    EXPECT_FALSE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Invalid);

    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;
    palette[12] = palette[28] = 2;
    frames[0].palette = palette;
    frames[0].model[3].y = 3;
    frames[0].frame.gravity = {};
    frames[0].morph.x = 1;
    std::size_t calls = 0;
    bool advanced = false;
    {
        const Luminumbra::TestSupport::AllocationScope scope;
        advanced = cloth.advance(enabled, frames);
        calls = scope.calls();
    }
    ASSERT_TRUE(advanced);
    EXPECT_EQ(calls, 0u);
    const auto output = cloth.output(slot);
    ASSERT_EQ(output.result, Result::Simulated);
    ASSERT_EQ(output.deltas.size(), 3u);
    // The left sample lies inside the capsule and moves away. The morph takes the right
    // sample clear. Omitting the bind translation puts the capsule on the sample instead.
    EXPECT_LT(output.deltas[0].z, -0.045f);
    EXPECT_GT(output.deltas[1].z, -0.01f);
    EXPECT_NEAR(output.deltas[2].z, 0.5f * (output.deltas[0].z + output.deltas[1].z), 1e-6f);
    std::array<glm::vec3, 5> local{}, observer{};
    local[4].z = observer[4].z = 0.02f;
    ASSERT_TRUE(output.apply(local));
    ASSERT_TRUE(output.apply(observer));
    EXPECT_EQ(local, observer);
    EXPECT_EQ(local[0], glm::vec3(0));
    EXPECT_FLOAT_EQ(local[4].z, 0.02f + output.deltas[2].z);
    EXPECT_FALSE(output.apply(std::span(local).first(4)));

    // Turn the mesh around the vertical axis. Both sample and collider must follow.
    frames[0].model[0].x = -1;
    frames[0].model[2].z = -1;
    frames[0].frame.teleport = true;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    ASSERT_EQ(cloth.output(slot).result, Result::Simulated);
    EXPECT_GT(cloth.output(slot).deltas[0].z, 0.045f);

    frames[0].palette = {};
    frames[0].frame.visible = false;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Frozen);
    frames[0].frame.visible = true;
    frames[0].frame.distance = 24;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Skinned);
    EXPECT_FALSE(cloth.output(slot).apply(local));
    EXPECT_EQ(local, observer);
}

TEST(ClothPresentation, IndependentLayersAgreeAcrossJobAndCallerExecution) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
    ASSERT_TRUE(skin) << error;
    Presentation serial, parallel;
    std::array<SkinFrame, 4> frames{};
    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        serial.add(skin);
        parallel.add(skin);
        frames[i].palette = palette;
        frames[i].frame.wind.x = static_cast<float>(i);
        frames[i].frame.distance = i % 2 ? 12.0f : 0.0f;
    }
    Luminumbra::JobSystem jobs;
    jobs.startup(2);
    for (int f = 0; f < 60; ++f) {
        palette[12] = 0.1f * std::sin(f * 0.1f);
        ASSERT_TRUE(serial.advance({true}, frames));
        bool advanced = false;
        std::size_t calls = 0;
        {
            const Luminumbra::TestSupport::AllocationScope scope;
            advanced = parallel.advance({true}, frames, &jobs);
            calls = scope.calls();
        }
        ASSERT_TRUE(advanced);
        EXPECT_EQ(calls, 0u);
        EXPECT_EQ(parallel.jobs_submitted(), frames.size() - 1);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto a = serial.output(i).deltas;
            const auto b = parallel.output(i).deltas;
            ASSERT_FALSE(a.empty());
            ASSERT_EQ(a.size(), b.size());
            ASSERT_EQ(std::memcmp(a.data(), b.data(), a.size_bytes()), 0);
        }
    }
    EXPECT_NE(parallel.output(0).deltas.front(), parallel.output(3).deltas.front());
    jobs.shutdown();
    EXPECT_TRUE(parallel.advance({true}, frames, &jobs));
    EXPECT_EQ(parallel.jobs_submitted(), 0u);
}
} // namespace
