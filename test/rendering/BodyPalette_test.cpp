// Palette reduction and body kit staging: protected frames, weight renormalization, count
// budgets with proxy fallback, and admission of a generated rig generation without any producer
// GLB. Expected weights are worked by hand in the comments.

#include "../support/UniqueTempPath.h"
#include "luminumbra_client/app/BodyKit.h"
#include "luminumbra_common/animation/BodyPalette.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/RigGeometry.h"
#include <nlohmann/json.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

// Defined beside the root path tests: the generated rig header stays out of this unit.
namespace Luminumbra::BodyKitFixture {
void WriteBipedSources(const std::filesystem::path& dir, const std::vector<std::string>& clips);
} // namespace Luminumbra::BodyKitFixture

namespace {

namespace fs = std::filesystem;
using luminumbra::animation::Lms2Joint;
using luminumbra::animation::SkinnedMeshAsset;
using luminumbra::animation::SkinnedVertexData;
using namespace luminumbra::body;
using Luminumbra::Client::App::BodyKit;
using Luminumbra::Client::App::LoadBodyKit;

// A 30-joint chain, 0.1 m per link straight up.
SkinnedMeshAsset Chain() {
    SkinnedMeshAsset mesh;
    for (int i = 0; i < 30; ++i) {
        Lms2Joint j;
        j.nameHash = luminumbra::animation::HashJointName("link" + std::to_string(i));
        j.parentIndex = i - 1;
        j.localTranslation[1] = i == 0 ? 0.0f : 0.1f;
        mesh.joints.push_back(j);
    }
    mesh.header.jointCount = 30;
    mesh.header.boundingSphere[1] = 1.5f;
    mesh.header.boundingSphere[3] = 1.6f;
    return mesh;
}

SkinnedVertexData Vertex(std::array<uint8_t, 4> joints, std::array<uint8_t, 4> weights) {
    SkinnedVertexData v{};
    std::copy(joints.begin(), joints.end(), v.joints);
    std::copy(weights.begin(), weights.end(), v.weights);
    return v;
}

std::vector<bool> Keep(std::initializer_list<int> joints) {
    std::vector<bool> keep(30, false);
    for (const int j : joints)
        keep[static_cast<size_t>(j)] = true;
    return keep;
}

void ExpectNormalized(const BodyPalette& p) {
    for (const auto& v : p.vertices) {
        int sum = 0;
        for (int k = 0; k < 4; ++k) {
            sum += v.weights[k];
            if (v.weights[k] != 0) {
                EXPECT_LT(v.joints[k], p.slots.size());
            }
        }
        EXPECT_EQ(sum, 255);
    }
}

} // namespace

// Influences collapse to the nearest retained ancestor, merge, and renormalize to 255 with the
// largest remainder; the count budgets switch to a proxy; a protected frame never collapses.
TEST(BodyRootPathAndLod, ProtectedBudgetsAndWeights) {
    auto mesh = Chain();
    mesh.vertices = {
        Vertex({6, 7, 8, 9}, {64, 64, 64, 63}),   // all collapse into joint 5
        Vertex({4, 5, 6, 11}, {100, 100, 50, 5}), // 4->0, 5 and 6->5, 11->10
        Vertex({1, 11, 21, 29}, {1, 1, 1, 1}),    // four slots of 1/4 each
        Vertex({3, 0, 0, 0}, {255, 0, 0, 0}),
    };
    const auto far = Keep({0, 5, 10, 15, 20, 25});
    BodyPalette p;
    PaletteError error;
    ASSERT_TRUE(ReducePalette(mesh, far, {}, PaletteTier::Far, p, error)) << error.message;
    EXPECT_FALSE(p.proxy);
    EXPECT_EQ(p.slots, (std::vector<uint32_t>{0, 5, 10, 15, 20, 25}));
    EXPECT_EQ(p.retainedCount, 6u);
    EXPECT_EQ(p.jointRemap[9], 5u);
    EXPECT_EQ(p.jointRemap[29], 25u);
    ASSERT_EQ(p.vertices.size(), 4u);
    // 255 on slot 1 (joint 5).
    EXPECT_EQ(p.vertices[0].joints[0], 1);
    EXPECT_EQ(p.vertices[0].weights[0], 255);
    EXPECT_EQ(p.vertices[0].weights[1], 0);
    // Slot 1 = 150, slot 0 = 100, slot 2 = 5, already 255.
    EXPECT_EQ((std::array<int, 3>{
                  p.vertices[1].joints[0], p.vertices[1].joints[1], p.vertices[1].joints[2]}),
              (std::array<int, 3>{1, 0, 2}));
    EXPECT_EQ((std::array<int, 3>{
                  p.vertices[1].weights[0], p.vertices[1].weights[1], p.vertices[1].weights[2]}),
              (std::array<int, 3>{150, 100, 5}));
    // Slots 0, 2, 4, 5 at 63.75 each: 63 each plus the three leftover units to the lower slots.
    EXPECT_EQ((std::array<int, 4>{p.vertices[2].joints[0],
                                  p.vertices[2].joints[1],
                                  p.vertices[2].joints[2],
                                  p.vertices[2].joints[3]}),
              (std::array<int, 4>{0, 2, 4, 5}));
    EXPECT_EQ((std::array<int, 4>{p.vertices[2].weights[0],
                                  p.vertices[2].weights[1],
                                  p.vertices[2].weights[2],
                                  p.vertices[2].weights[3]}),
              (std::array<int, 4>{64, 64, 64, 63}));
    ExpectNormalized(p);
    // The longest collapsed chain that skins a vertex is 9 -> 5 (0.4 m), so the sphere grows by
    // 0.8 m and never shrinks.
    EXPECT_GE(p.boundingSphere[3], 1.6f + 0.8f);
    EXPECT_LT(p.boundingSphere[3], 1.6f + 0.8f + 1e-4f);
    EXPECT_EQ(p.boundingSphere[1], 1.5f);

    // Influence order inside a vertex does not matter.
    auto permuted = mesh;
    permuted.vertices[1] = Vertex({11, 6, 5, 4}, {5, 50, 100, 100});
    permuted.vertices[2] = Vertex({29, 21, 11, 1}, {1, 1, 1, 1});
    BodyPalette q;
    ASSERT_TRUE(ReducePalette(permuted, far, {}, PaletteTier::Far, q, error));
    for (size_t i = 0; i < 4; ++i) {
        EXPECT_TRUE(std::equal(std::begin(q.vertices[i].joints),
                               std::end(q.vertices[i].joints),
                               std::begin(p.vertices[i].joints)))
            << i;
        EXPECT_TRUE(std::equal(std::begin(q.vertices[i].weights),
                               std::end(q.vertices[i].weights),
                               std::begin(p.vertices[i].weights)))
            << i;
        EXPECT_TRUE(std::equal(std::begin(q.vertices[i].pos),
                               std::end(q.vertices[i].pos),
                               std::begin(p.vertices[i].pos)))
            << i;
    }

    // Budgets: 30 retained joints fit near (256) and mid (64) but not far (24).
    const std::vector<bool> all(30, true);
    BodyPalette near, mid, proxy;
    ASSERT_TRUE(ReducePalette(mesh, all, {}, PaletteTier::Near, near, error));
    ASSERT_TRUE(ReducePalette(mesh, all, {}, PaletteTier::Mid, mid, error));
    ASSERT_TRUE(ReducePalette(mesh, all, {}, PaletteTier::Far, proxy, error));
    EXPECT_FALSE(near.proxy);
    EXPECT_FALSE(mid.proxy);
    EXPECT_EQ(near.slots.size(), 30u);
    EXPECT_EQ(near.boundingSphere[3], 1.6f);
    ExpectNormalized(near);
    EXPECT_TRUE(proxy.proxy);
    EXPECT_EQ(proxy.retainedCount, 30u);
    EXPECT_TRUE(proxy.slots.empty());
    EXPECT_TRUE(proxy.vertices.empty());

    // A protected frame on a collapsed joint is refused with its shift.
    EXPECT_FALSE(ReducePalette(mesh, far, {{"socket:grip", 7}}, PaletteTier::Far, p, error));
    EXPECT_EQ(error.rule, "palette.protected");
    EXPECT_NE(error.message.find("move 200 mm"), std::string::npos) << error.message;
    EXPECT_TRUE(ReducePalette(mesh, far, {{"socket:grip", 5}}, PaletteTier::Far, p, error));

    // Malformed influences.
    auto bad = mesh;
    bad.vertices[3] = Vertex({3, 0, 0, 0}, {0, 0, 0, 0});
    EXPECT_FALSE(ReducePalette(bad, far, {}, PaletteTier::Far, p, error));
    EXPECT_EQ(error.rule, "palette.weights");
    bad.vertices[3] = Vertex({30, 0, 0, 0}, {255, 0, 0, 0});
    EXPECT_FALSE(ReducePalette(bad, far, {}, PaletteTier::Far, p, error));
    EXPECT_EQ(error.rule, "palette.weights");
    EXPECT_FALSE(ReducePalette(mesh, std::vector<bool>(30, false), {}, PaletteTier::Far, p, error));
    EXPECT_EQ(error.rule, "palette.retain");
}

// ---------------------------------------------------------------------------------------------
// A generated biped imported by the asset processor, then admitted as a body kit.
// ---------------------------------------------------------------------------------------------
namespace {

class TempDir {
public:
    TempDir()
        : path_(Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_body_kit_")) {}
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

std::string ReadText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Import, then delete every source so only compiled outputs remain.
bool ImportCompiledOnly(const fs::path& dir, const std::vector<std::string>& clips) {
    Luminumbra::BodyKitFixture::WriteBipedSources(dir, clips);
    testing::internal::CaptureStderr();
    const bool ok = process_gltf_checked((dir / "rig.gltf").string(), (dir / "rig.lmesh").string());
    const auto errors = testing::internal::GetCapturedStderr();
    EXPECT_TRUE(ok) << errors;
    fs::remove(dir / "rig.gltf");
    fs::remove(dir / "rig.body_rig_source.json");
    return ok;
}

uint16_t RoleIndex(const RigGeometry& g, const std::string& id) {
    for (size_t r = 0; r < g.roles.size(); ++r)
        if (g.roles[r].id == id)
            return static_cast<uint16_t>(r);
    ADD_FAILURE() << "no role " << id;
    return 0;
}

uint32_t RoleJoint(const RigCompanion& c, const std::string& id) {
    const auto role = RoleIndex(*c.geometry, id);
    for (const auto& b : c.visual->bindings)
        if (b.role == role)
            return b.joint;
    ADD_FAILURE() << "role " << id << " is unbound";
    return 0;
}

const PaletteAnchor* Anchor(const BodyPalette& p, const std::string& id) {
    for (const auto& a : p.anchors)
        if (a.id == id)
            return &a;
    return nullptr;
}

std::string RefusalOf(const fs::path& manifest, const std::string& pin) {
    try {
        (void)LoadBodyKit(manifest, pin);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "accepted";
}

} // namespace

// The generated biped admits as a body kit from compiled outputs only. Every tier keeps the eye
// ancestors, both grips and both feet at their exact bind frames, fits its budget and keeps the
// authority (phase, contacts) untouched. Core clips stage separately and their absence is listed.
TEST(BodyRootPathAndLod, ProtectedKitStagesGeneratedBiped) {
    const TempDir temp;
    const auto& dir = temp.path();
    ASSERT_TRUE(ImportCompiledOnly(dir, {"idle", "walk", "wave"}));
    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto ext = entry.path().extension().string();
        EXPECT_TRUE(ext != ".glb" && ext != ".gltf") << entry.path().filename();
    }
    const auto manifest = dir / "rig.body_rig.manifest.json";
    const auto pin = Sha256Hex(ReadText(manifest));

    BodyKit kit;
    try {
        kit = LoadBodyKit(manifest, pin);
    } catch (const std::invalid_argument& e) {
        FAIL() << e.what();
    }
    ASSERT_TRUE(kit.companion && kit.mesh);
    EXPECT_EQ(kit.manifestSha256, pin);
    ASSERT_EQ(kit.rootPaths.size(), 1u);
    const auto& path = kit.rootPaths.front().path;
    EXPECT_EQ(path.actionPath, 2u);
    ASSERT_EQ(path.steps.size(), 2u);
    EXPECT_EQ(RootPathPoint(path, 2).z, 120);
    ASSERT_EQ(kit.coreClips.size(), 2u);
    EXPECT_TRUE(kit.coreClips.contains("idle"));
    EXPECT_TRUE(kit.coreClips.contains("walk"));
    EXPECT_EQ(kit.coreClips.at("walk").file, "rig.walk.lanim");
    EXPECT_EQ(kit.missingCoreClips, (std::vector<std::string>{"run", "stance"}));
    ASSERT_EQ(kit.clips.size(), 1u);
    EXPECT_EQ(kit.clips[0].name, "wave");
    EXPECT_EQ(kit.clips[0].sha256, Sha256Hex(ReadText(dir / "rig.wave.lanim")));

    // Authority is not a palette input: geometry and digests match an independent readback.
    RigCompanion reread;
    RigError rigError;
    ASSERT_TRUE(ReadRigCompanion(ReadText(dir / "rig.body_rig.json"), reread, rigError));
    EXPECT_EQ(kit.companion->authoritySha256, reread.authoritySha256);
    EXPECT_EQ(*kit.companion->geometry, *reread.geometry);
    EXPECT_EQ(kit.companion->geometry->gait, reread.geometry->gait);

    const auto& c = *kit.companion;
    const auto& joints = kit.mesh->joints;
    const uint32_t head = RoleJoint(c, "head");
    const uint32_t neck = RoleJoint(c, "neck");
    // A reduction that drops an eye ancestor or a grip joint is refused, never silently remapped:
    // the anchor would ride its parent and move.
    const auto anchors = ProtectedPaletteAnchors(c);
    for (const auto& [dropped, anchorId] : std::array<std::pair<const char*, const char*>, 2>{
             {{"head", "eye:eye"}, {"hand_l", "socket:grip_l"}}}) {
        SCOPED_TRACE(dropped);
        std::vector<bool> keep(joints.size(), true);
        keep[RoleJoint(c, dropped)] = false;
        BodyPalette reduced;
        PaletteError reduceError;
        EXPECT_FALSE(
            ReducePalette(*kit.mesh, keep, anchors, PaletteTier::Mid, reduced, reduceError));
        EXPECT_EQ(reduceError.rule, "palette.protected");
        EXPECT_NE(reduceError.message.find(anchorId), std::string::npos) << reduceError.message;
    }

    const std::array<std::pair<const char*, std::string>, 5> required{{
        {"eye:eye", "head"},
        {"socket:grip_l", "hand_l"},
        {"socket:grip_r", "hand_r"},
        {"contact:leg_l", "foot_l"},
        {"contact:leg_r", "foot_r"},
    }};
    for (size_t tier = 0; tier < 3; ++tier) {
        SCOPED_TRACE(tier);
        const auto& p = kit.palettes[tier];
        EXPECT_EQ(p.tier, static_cast<PaletteTier>(tier));
        EXPECT_FALSE(p.proxy);
        EXPECT_LE(p.slots.size(), kPaletteBudget[tier]);
        ExpectNormalized(p);
        EXPECT_GE(p.boundingSphere[3], kit.mesh->header.boundingSphere[3]);
        for (const auto& [id, role] : required) {
            SCOPED_TRACE(id);
            const auto* anchor = Anchor(p, id);
            if (anchor == nullptr) {
                ADD_FAILURE() << "missing anchor";
                continue;
            }
            EXPECT_EQ(anchor->joint, RoleJoint(c, role));
            EXPECT_EQ(p.jointRemap[anchor->joint], anchor->joint);
            EXPECT_EQ(JointBindGlobal(joints, p.jointRemap[anchor->joint]),
                      JointBindGlobal(joints, RoleJoint(c, role)));
        }
        EXPECT_EQ(p.jointRemap[neck], neck);
        EXPECT_EQ(p.jointRemap[head], head);
    }
    EXPECT_EQ(kit.palettes[0].slots.size(), joints.size());
    EXPECT_LT(kit.palettes[1].slots.size(), joints.size());
}

TEST(BodyRootPathAndLod, ProtectedKitRefusesStaleGenerations) {
    const TempDir temp;
    const auto& dir = temp.path();
    ASSERT_TRUE(ImportCompiledOnly(dir, {"idle"}));
    const auto manifest = dir / "rig.body_rig.manifest.json";
    const auto bytes = ReadText(manifest);
    const auto pin = Sha256Hex(bytes);
    EXPECT_EQ(RefusalOf(manifest, pin), "accepted");

    // A manifest other than the reviewed one is stale, even when it is otherwise valid.
    const std::string other(64, '0');
    EXPECT_EQ(RefusalOf(manifest, other).rfind("kit.stale:", 0), 0u);
    std::ofstream(manifest, std::ios::binary) << bytes << "\n";
    EXPECT_EQ(RefusalOf(manifest, pin).rfind("kit.stale:", 0), 0u);
    std::ofstream(manifest, std::ios::binary) << bytes;

    // A file that no longer matches the reviewed manifest refuses the whole generation.
    const auto clip = dir / "rig.idle.lanim";
    const auto clipBytes = ReadText(clip);
    std::string changed = clipBytes;
    changed[changed.size() - 1] = static_cast<char>(changed.back() ^ 1);
    std::ofstream(clip, std::ios::binary) << changed;
    EXPECT_EQ(RefusalOf(manifest, pin).rfind("kit.generation:", 0), 0u);
    std::ofstream(clip, std::ios::binary) << clipBytes;
    EXPECT_EQ(RefusalOf(manifest, pin), "accepted");
}

TEST(BodyRootPathAndLod, KitPinsRootPathsAndRefusesLegacyManifest) {
    const TempDir temp;
    const auto& dir = temp.path();
    ASSERT_TRUE(ImportCompiledOnly(dir, {"idle"}));
    const auto manifest = dir / "rig.body_rig.manifest.json";
    const auto bytes = ReadText(manifest);
    auto doc = nlohmann::json::parse(bytes);
    ASSERT_EQ(doc.at("schema"), "luminumbra.body_rig.manifest.v2");
    ASSERT_EQ(doc.at("version"), 2);
    const auto path = dir / "rig.root_path_2.json";
    const auto baked = ReadText(path);
    const auto& listing = doc.at("root_paths");
    ASSERT_EQ(listing.size(), 1u);
    EXPECT_EQ(listing.at(0).at("sha256"), Sha256Hex(baked));
    const auto pin = Sha256Hex(bytes);
    EXPECT_EQ(RefusalOf(manifest, pin), "accepted");
    std::ofstream(path, std::ios::binary) << baked << " ";
    EXPECT_TRUE(RefusalOf(manifest, pin).starts_with("kit.generation:"));
    fs::remove(path);
    EXPECT_TRUE(RefusalOf(manifest, pin).starts_with("kit.generation:"));
    std::ofstream(path, std::ios::binary) << baked;
    auto changed = doc;
    changed["root_paths"][0]["definition"]["knots"][1][3] = 121;
    std::ofstream(manifest, std::ios::binary) << changed.dump();
    EXPECT_TRUE(RefusalOf(manifest, Sha256Hex(changed.dump())).starts_with("kit.generation:"));
    doc.erase("root_paths");
    std::ofstream(manifest, std::ios::binary) << doc.dump();
    EXPECT_TRUE(RefusalOf(manifest, Sha256Hex(doc.dump())).starts_with("kit.generation:"));
    doc["version"] = 1;
    doc["schema"] = "luminumbra.body_rig.manifest.v1";
    std::ofstream(manifest, std::ios::binary) << doc.dump();
    EXPECT_TRUE(RefusalOf(manifest, Sha256Hex(doc.dump())).starts_with("kit.generation:"));
}
