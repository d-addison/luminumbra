#include "../../tools/ActionCompression.h"
#include "../support/AllocationScope.h"
#include "../support/UniqueTempPath.h"
#include "app/BodyKit.h"
#include "game/CharacterModels.h"
#include "game/OwnBody.h"
#include "luminumbra_common/core/BoundedFile.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "player/BodyView.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <numbers>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(__CYGWIN__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace Luminumbra::BodyKitFixture {
void WriteActionSources(const std::filesystem::path& dir, bool helper);
void WriteTiltedActionSources(const std::filesystem::path& dir, int axis);
} // namespace Luminumbra::BodyKitFixture

namespace {

namespace fs = std::filesystem;
namespace anim = luminumbra::animation;
namespace body = luminumbra::body;
using namespace Luminumbra::Client;
using Json = nlohmann::json;

std::string Bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void Write(const fs::path& path, const Json& document) {
    std::ofstream(path, std::ios::binary) << document.dump();
}

void AssertBoneLengthsConstant(const anim::Skeleton& skeleton,
                               const anim::Pose& bind,
                               const anim::Pose& pose) {
    anim::BodyModelPose rest;
    anim::BodyModelPose current;
    anim::ComputeBodyModelPose(skeleton, bind, rest);
    anim::ComputeBodyModelPose(skeleton, pose, current);
    const auto dist = [](const anim::BodyVec3& a, const anim::BodyVec3& b) {
        const float dx = a[0] - b[0];
        const float dy = a[1] - b[1];
        const float dz = a[2] - b[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    for (std::size_t j = 0; j < skeleton.joints.size(); ++j) {
        const int parent = skeleton.joints[j].parentIndex;
        if (parent < 0) {
            continue;
        }
        const auto p = static_cast<std::size_t>(parent);
        EXPECT_NEAR(dist(current.position[j], current.position[p]),
                    dist(rest.position[j], rest.position[p]),
                    1e-5f)
            << "joint " << j;
    }
}

std::size_t FindJoint(const anim::Skeleton& skeleton, const char* name) {
    const auto& joints = skeleton.joints;
    const auto it =
        std::ranges::find(joints, anim::HashJointName(name), &anim::SkeletonJoint::nameHash);
    EXPECT_NE(it, joints.end()) << name;
    return static_cast<std::size_t>(it - joints.begin());
}

glm::vec3 JointPosition(const anim::Skeleton& skeleton, const anim::Pose& pose, std::size_t joint) {
    std::array<float, 16> matrix{};
    EXPECT_TRUE(anim::ComputeJointMatrix(skeleton, pose, joint, matrix.data()));
    return {matrix[12], matrix[13], matrix[14]};
}

glm::vec3 JointForward(const anim::Skeleton& skeleton, const anim::Pose& pose, std::size_t joint) {
    std::array<float, 16> matrix{};
    EXPECT_TRUE(anim::ComputeJointMatrix(skeleton, pose, joint, matrix.data()));
    return {matrix[8], matrix[9], matrix[10]};
}

#if defined(_WIN32) && !defined(__CYGWIN__)
double CalibrateMicrosPerThreadCycle() {
    double best = 0.0;
    volatile std::uint64_t sink = 0;
    for (int trial = 0; trial < 5; ++trial) {
        ULONG64 c0 = 0;
        ULONG64 c1 = 0;
        if (!QueryThreadCycleTime(GetCurrentThread(), &c0)) {
            return 0.0;
        }
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) {
            for (int k = 0; k < 4096; ++k) {
                sink = sink * 6364136223846793005ULL + 1ULL;
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        if (!QueryThreadCycleTime(GetCurrentThread(), &c1) || c1 <= c0) {
            continue;
        }
        const double wallUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
        const double ratio = wallUs / static_cast<double>(c1 - c0);
        if (ratio > 0.0 && (best == 0.0 || ratio < best)) {
            best = ratio;
        }
    }
    return best;
}
#endif

struct ThreadClockSample {
    double micros = 0.0;
    bool perThreadCpu = false;
};

ThreadClockSample ThreadNowMicros() {
    // Check Win32 first so MinGW-w64 uses sub-nanosecond QueryThreadCycleTime instead of
    // winpthreads' 15.6 ms GetThreadTimes CLOCK_THREAD_CPUTIME_ID wrapper.
#if defined(_WIN32) && !defined(__CYGWIN__)
    static const double kMicrosPerCycle = CalibrateMicrosPerThreadCycle();
    ULONG64 cycles = 0;
    if (kMicrosPerCycle > 0.0 && QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
        return {static_cast<double>(cycles) * kMicrosPerCycle, true};
    }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return {static_cast<double>(ts.tv_sec) * 1e6 + static_cast<double>(ts.tv_nsec) * 1e-3,
                true};
    }
#endif
    return {std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            false};
}

Json Actions() {
    const auto base = Json::parse(R"({
        "item":"tool","action":"chop","clip":"swing","rate":60,"first":0,"last":60,
        "mask":{"spine":0.25,"chest":0.75,"upper_arm_r":1,"forearm_r":1,"hand_r":1},
        "grip":"grip_r","contact":"grip_r","response":[20,4,0.03],
        "markers":[{"frame":6,"kind":"sound"},{"frame":30,"kind":"hit"},
                   {"frame":30,"kind":"flame"},{"frame":51,"kind":"link"}],
        "pivots":[{"id":"hinge","parent":null,"axis":[0,0,1],"point_m":[0,0.1,0],
                   "keys":[[0,0],[60,20]]}],
        "camera":[[0,0,0,0],[30,1,0,0],[60,0,0,0]]
    })");
    Json result = {{"schema", "luminumbra.actions.v1"}, {"entries", Json::array()}};
    for (const bool animated : {false, true}) {
        for (const bool full : {false, true}) {
            auto entry = base;
            entry["style"] = animated ? "animated" : "realistic";
            entry["variant"] = full ? "full" : "upper";
            if (full) {
                entry["mask"] = "full";
            }
            if (animated) {
                entry["clip"] = "expressive";
            }
            result["entries"].push_back(entry);
            entry["action"] = "recover";
            entry["clip"] = "return";
            result["entries"].push_back(entry);
        }
    }
    return result;
}

class CharacterActions : public ::testing::Test {
protected:
    fs::path dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("action_");
    fs::path manifest = dir / "rig.body_rig.manifest.json";
    fs::path actions = dir / "rig.actions.json";
    CharacterModels models;
    const CharacterFigure* figure = nullptr;

    void TearDown() override {
        std::error_code error;
        fs::remove_all(dir, error);
    }

    void Sources(bool helper) {
        Luminumbra::BodyKitFixture::WriteActionSources(dir, helper);
        const auto path = dir / "rig.gltf";
        auto asset = Json::parse(Bytes(path));
        const auto joint = [&](const char* name) {
            std::size_t index = 0;
            for (const auto& node : asset.at("nodes")) {
                if (node.at("name") == name) {
                    break;
                }
                ++index;
            }
            return index;
        };
        const auto hand = joint("hand_r");
        const auto spine = joint("spine");
        ASSERT_LT(hand, asset.at("nodes").size());
        ASSERT_LT(spine, asset.at("nodes").size());
        for (auto& clip : asset.at("animations")) {
            const auto name = clip.at("name").get<std::string>();
            if (name == "swing" || name == "expressive" || name == "return") {
                auto channel = clip.at("channels").back();
                ASSERT_EQ(channel.at("target").at("path"), "rotation");
                channel["target"]["node"] = hand;
                clip["channels"].push_back(channel);
                channel["target"]["node"] = spine;
                clip["channels"].push_back(channel);
            }
        }
        Write(path, asset);
        Write(dir / "rig.actions_source.json", Actions());
    }

    bool Import() const {
        return process_gltf_checked((dir / "rig.gltf").string(), (dir / "rig.lmesh").string());
    }

    void Install(bool animated = false, bool helper = false) {
        Sources(helper);
        ASSERT_TRUE(Import());
        Json role = {
            {"kit", manifest.filename().string()},
            {"actions",
             {{"file", actions.filename().string()}, {"sha256", body::Sha256Hex(Bytes(actions))}}}};
        Json pack = {
            {"schema", kCharacterPackSchema},
            {"race", "fixture"},
            {"action_style", animated ? "animated" : "realistic"},
            {"clip_speeds_m_s", {{"walk", 1.25}, {"jog", 3.6}, {"run", 6}, {"crouch_walk", 1.8}}},
            {"roles", {{"player", role}}}};
        Write(dir / kCharacterPackFile, pack);
        models.Clear();
        std::vector<std::string> errors;
        ASSERT_TRUE(models.LoadPack(dir, {}, errors)) << (errors.empty() ? "" : errors.front());
        figure = models.Find("fixture", CharacterRole::Player);
        ASSERT_NE(figure, nullptr);
        ASSERT_NE(figure->Actions(), nullptr);
    }
};

struct Player {
    App::FigurePlay play;
    anim::Pose pose;
    App::FigureMotion motion;
    App::FigureAction input;

    Player() {
        input.current = {"tool", "chop", 1};
        motion.action = &input;
    }
    void Step(const App::PlayerFigure& model, float progress, float seconds) {
        input.progress = progress;
        model.Pose(motion, seconds, play, pose);
    }
    // Start on the requested pose. Replaying a past hit would hold its contact frame
    // for one picture and turn the catch-up jump into the measured angular speed.
    void StartAt(const App::PlayerFigure& model, float progress) {
        input.historical = true;
        Step(model, progress, 0);
        input.historical = false;
        ASSERT_NE(play.Action(), nullptr);
        ASSERT_NE(play.Action()->clip, nullptr);
        ASSERT_NEAR(play.Action()->frame, play.Action()->clip->Frame(progress), 1e-5f);
    }
};

TEST_F(CharacterActions, UnpinnedRolesKeepTheirMovementAndNeedNoActionState) {
    ASSERT_NO_FATAL_FAILURE(Install());
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    std::vector<std::string> errors;
    CharacterPack parsed;
    pack["action_style"] = "invalid";
    EXPECT_FALSE(ParseCharacterPack(pack.dump(), parsed, errors));
    pack.erase("action_style");
    auto& role = pack["roles"]["player"];
    role["actions"]["file"] = "../rig.actions.json";
    errors.clear();
    EXPECT_FALSE(ParseCharacterPack(pack.dump(), parsed, errors));
    role.erase("actions");
    Write(dir / kCharacterPackFile, pack);
    CharacterModels legacy;
    errors.clear();
    ASSERT_TRUE(legacy.LoadPack(dir, {}, errors));
    const auto* movement = legacy.Find("fixture", CharacterRole::Player);
    ASSERT_NE(movement, nullptr);
    EXPECT_EQ(movement->Actions(), nullptr);
    Player idle;
    Player requested;
    idle.motion.action = nullptr;
    for (const float speed : {0.0f, 1.25f, 3.6f, 6.0f, 0.0f}) {
        idle.motion.speed = requested.motion.speed = speed;
        idle.Step(*movement, 0, 0.05f);
        requested.Step(*movement, 0.5f, 0.05f);
        EXPECT_EQ(requested.play.Action(), nullptr);
        EXPECT_EQ(anim::PoseChecksum(idle.pose), anim::PoseChecksum(requested.pose));
    }
}

TEST_F(CharacterActions, StagesExtraClipsAndRefusesStaleOrInconsistentGenerations) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto manifestHash = body::Sha256Hex(Bytes(manifest));
    const auto hash = body::Sha256Hex(Bytes(actions));
    const auto kit = App::LoadBodyKit(manifest, manifestHash, actions, hash);
    ASSERT_NE(kit.actions, nullptr);
    EXPECT_EQ(kit.actions->manifestSha256, manifestHash);
    EXPECT_EQ(kit.actions->clips.size(), 8u);
    const auto* chop = kit.actions->Find("tool", "chop", anim::ActionStyle::Realistic, false);
    ASSERT_NE(chop, nullptr);
    EXPECT_EQ(chop->name, "swing");
    ASSERT_FALSE(chop->clip->tracks.empty());
    EXPECT_LT(chop->clip->tracks.front().times.size(), 61u);
    EXPECT_THROW((void)App::LoadBodyKit(manifest, manifestHash, actions, manifestHash),
                 std::invalid_argument);
    auto doc = Json::parse(Bytes(actions));
    doc["manifest_sha256"] = hash;
    Write(actions, doc);
    EXPECT_THROW(
        (void)App::LoadBodyKit(manifest, manifestHash, actions, body::Sha256Hex(Bytes(actions))),
        std::invalid_argument);
    for (int fault = 0; fault < 10; ++fault) {
        auto broken = Actions();
        auto& rows = broken["entries"];
        auto& first = rows.at(0);
        switch (fault) {
            case 0:
                rows.erase(rows.begin());
                break;
            case 1:
                first["mask"]["foot_r"] = 1;
                break;
            case 2:
                first["contact"] = "missing";
                break;
            case 3:
                first["pivots"][0]["parent"] = "hinge";
                break;
            case 4:
                first["markers"][0]["frame"] = 40;
                break;
            case 5:
                first["markers"][0]["frame"] = 5;
                break;
            case 6:
                first["last"] = 61;
                break;
            case 7:
                first["mask"]["hips"] = 0.01;
                break;
            case 8:
                first["clip"] = "return";
                break; // different grip at the hit
            default:
                first["clip"] = "absent";
                break;
        }
        Write(dir / "rig.actions_source.json", broken);
        EXPECT_FALSE(Import()) << fault;
        EXPECT_EQ(body::Sha256Hex(Bytes(manifest)), manifestHash);
        broken["manifest_sha256"] = manifestHash;
        Write(actions, broken);
        EXPECT_THROW((void)App::LoadBodyKit(
                         manifest, manifestHash, actions, body::Sha256Hex(Bytes(actions))),
                     std::invalid_argument)
            << fault;
    }
}

TEST_F(CharacterActions, PlaybackOwnsItsGenerationAndRebindsAfterThePackIsGone) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    player.input.accepted = {"tool", "recover", 2};
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.4f, 0.1f);
    const auto joints = player.pose.joints.size();
    ASSERT_NE(player.play.actions, nullptr);
    std::weak_ptr<const anim::ActionSet> prior = player.play.actions->generation;
    models.Clear();
    ASSERT_FALSE(prior.expired());
    EXPECT_EQ(player.play.Action()->clip->name, "swing");
    ASSERT_NO_FATAL_FAILURE(Install(true, true));
    ASSERT_GT(figure->skeleton().joints.size(), joints);
    player.Step(*figure, 0.42f, 0.01f);
    ASSERT_NE(player.play.Action()->clip, nullptr);
    EXPECT_EQ(player.play.Action()->clip->name, "expressive");
    EXPECT_EQ(player.play.actions->generation.get(), figure->Actions());
    EXPECT_EQ(player.play.actions->last.joints.size(), figure->skeleton().joints.size());
    EXPECT_EQ(player.play.actions->arcs.size(), figure->skeleton().joints.size());
    EXPECT_EQ(player.play.actions->fading.size(), figure->skeleton().joints.size());
    EXPECT_EQ(player.play.Action()->count, 0u);
    player.input.current = {"", "", 2};
    player.Step(*figure, 0.05f, 0.01f);
    ASSERT_NE(player.play.Action()->clip, nullptr);
    EXPECT_EQ(player.play.Action()->clip->name, "return");
    EXPECT_TRUE(prior.expired());
}

TEST_F(CharacterActions, OwnerRedressAndDirectRebindPreserveCrossingsAndCorrections) {
    ASSERT_NO_FATAL_FAILURE(Install());
    OwnBody own;
    auto view = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
    Player visitor;
    for (const float progress : {0.0f, 0.6f}) {
        visitor.Step(*figure, progress, 0.01f);
        ASSERT_NE(own.Dress(figure, view, visitor.motion, 0.01f), nullptr);
    }
    ASSERT_EQ(own.Action()->count, 3u);
    ASSERT_EQ(visitor.play.Action()->count, 3u);
    const auto* first = figure;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors));
    figure = models.Find("fixture", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    ASSERT_NE(figure, first);
    for (const float progress : {0.61f, 0.03f, 0.62f, 0.9f, 1.0f}) {
        visitor.Step(*figure, progress, 0.01f);
        const auto frame = own.Dress(figure, view, visitor.motion, 0.01f);
        ASSERT_NE(frame, nullptr);
        std::vector<float> palette;
        anim::ComputeJointPalette(figure->skeleton(), visitor.pose, palette);
        EXPECT_EQ(frame->palette, palette);
        const auto expected = progress == 0.9f ? 1u : 0u;
        EXPECT_EQ(own.Action()->count, expected);
        EXPECT_EQ(visitor.play.Action()->count, expected);
    }
}

TEST_F(CharacterActions, ReloadDuringARewindRemapsAnEditedMarkerList) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.6f, 0.1f);
    ASSERT_EQ(player.play.Action()->count, 3u);
    auto document = Json::parse(Bytes(actions));
    for (auto& row : document["entries"]) {
        auto& markers = row["markers"];
        const Json earlier = {{"kind", "sound"}, {"frame", 15}};
        markers.insert(markers.begin() + 1, earlier);
    }
    Write(actions, document);
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(actions));
    Write(dir / kCharacterPackFile, pack);
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors));
    const auto current = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(current, nullptr);
    player.Step(*current, 0.03f, 0.01f);
    player.Step(*current, 0.62f, 0.01f);
    EXPECT_EQ(player.play.Action()->count, 0u);
    player.Step(*current, 0.91f, 0.1f);
    ASSERT_EQ(player.play.Action()->count, 1u);
    EXPECT_EQ(player.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);
}

TEST_F(CharacterActions, ReadersSeeCompleteGenerationsAndFailedReloadLeavesOldFigure) {
    ASSERT_NO_FATAL_FAILURE(Install());
    static_assert(!std::is_move_constructible_v<CharacterModels> &&
                  !std::is_move_assignable_v<CharacterModels>);
    const auto original = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(original, nullptr);
    models.AssignTextureSets(7);
    const auto packFile = dir / kCharacterPackFile;
    auto pack = Json::parse(Bytes(packFile));
    pack["action_style"] = "animated";
    pack["roles"]["visitor"] = pack.at("roles").at("player");
    Write(packFile, pack);
    std::atomic<bool> valid{true};
    std::atomic<unsigned> pictures{0};
    std::atomic<bool> sawReplacement{false};
    std::jthread reader([&](const std::stop_token& stop) {
        Player player;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
            auto snapshot = models.Acquire("fixture", CharacterRole::Visitor);
            if (!snapshot || !snapshot->Actions() || snapshot->textureSet() != 7 ||
                !models.Acquire("fixture", CharacterRole::Player)) {
                valid = false;
                break;
            }
            player.Step(*snapshot, 0.4f, 0.01f);
            if (!player.play.Action() || !player.play.Action()->clip ||
                player.play.actions->generation.get() != snapshot->Actions()) {
                valid = false;
                break;
            }
            if (snapshot.get() != original.get()) {
                sawReplacement = player.play.Action()->clip->name == "expressive";
                break;
            }
            ++pictures;
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (valid && !pictures && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors));
    reader.join();
    ASSERT_TRUE(valid);
    EXPECT_TRUE(sawReplacement);
    EXPECT_GT(pictures.load(), 0u);
    EXPECT_EQ(models.size(), 2u);
    const auto current = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(current, nullptr);
    EXPECT_NE(current.get(), original.get());
    Player before;
    Player after;
    before.Step(*original, 0.25f, 0);
    after.Step(*current, 0.25f, 0);
    EXPECT_EQ(before.play.Action()->clip->name, "swing");
    EXPECT_EQ(after.play.Action()->clip->name, "expressive");
    pack["roles"]["visitor"]["actions"]["sha256"] = std::string(64, '0');
    Write(packFile, pack);
    EXPECT_FALSE(models.ReloadPack(dir, errors));
    EXPECT_EQ(models.Acquire("fixture", CharacterRole::Player), current);
    EXPECT_EQ(models.size(), 2u);
}

TEST_F(CharacterActions, SupersededFiguresAreReleasedAfterReloadEvenWhenLookedUpViaFind) {
    ASSERT_NO_FATAL_FAILURE(Install());
    ASSERT_NE(models.Find("fixture", CharacterRole::Player), nullptr);
    VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    ASSERT_NE(visitors.FigureFor({body::BodyKind::Avatar, 2, 1}), nullptr);
    std::weak_ptr<const CharacterFigure> superseded =
        models.Acquire("fixture", CharacterRole::Player);
    ASSERT_FALSE(superseded.expired());
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors));
    EXPECT_TRUE(superseded.expired());
}

TEST_F(CharacterActions, ReloadPackRejectsNewTexturesAfterTextureSetsWereAssigned) {
    ASSERT_NO_FATAL_FAILURE(Install());
    models.AssignTextureSets(7);
    const auto before = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(before, nullptr);
    const auto beforeTextures = models.textures();
    std::ofstream(dir / "fresh_albedo.ltex", std::ios::binary) << "stub";
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    pack["roles"]["player"]["albedo"] = "fresh_albedo.ltex";
    Write(dir / kCharacterPackFile, pack);
    std::vector<std::string> errors;
    EXPECT_FALSE(models.ReloadPack(dir, errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(models.Acquire("fixture", CharacterRole::Player), before);
    EXPECT_EQ(models.textures(), beforeTextures);
    EXPECT_EQ(before->textureSet(), 7);
}

TEST_F(CharacterActions, LoadsUtf8ActionFilename) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const std::string name = "\xC3\xA9.actions.json";
    const auto path = dir / Luminumbra::Filesystem::PathFromUtf8(name);
    fs::rename(actions, path);
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    pack["roles"]["player"]["actions"]["file"] = name;
    Write(dir / kCharacterPackFile, pack);
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors)) << (errors.empty() ? "" : errors.front());
    const auto loaded = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(loaded, nullptr);
    EXPECT_NE(loaded.get(), figure);
    EXPECT_NE(loaded->Actions(), nullptr);

    // Also stage the whole pack inside a UTF-8 directory so mesh/clip/companion paths stay UTF-8.
    const auto utf8Dir = dir / Luminumbra::Filesystem::PathFromUtf8("\xC3\xA9_pack");
    fs::create_directory(utf8Dir);
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            fs::copy_file(entry.path(), utf8Dir / entry.path().filename());
        }
    }
    CharacterModels utf8Models;
    errors.clear();
    ASSERT_TRUE(utf8Models.LoadPack(utf8Dir, {}, errors)) << (errors.empty() ? "" : errors.front());
    const auto utf8Figure = utf8Models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(utf8Figure, nullptr);
    EXPECT_NE(utf8Figure->Actions(), nullptr);
    EXPECT_NE(utf8Figure->mesh().find("\xC3\xA9_pack/"), std::string::npos);
    EXPECT_EQ(utf8Figure->mesh().find('\\'), std::string::npos);

    // Extend through actual mesh opening via PathFromUtf8.
    anim::SkinnedMeshAsset openedMesh;
    ASSERT_TRUE(anim::LoadSkinnedMeshAsset(Luminumbra::Filesystem::PathFromUtf8(utf8Figure->mesh()),
                                           openedMesh));
    EXPECT_EQ(openedMesh.header.jointCount, utf8Figure->skeleton().joints.size());
}

TEST_F(CharacterActions, NamedSimultaneousContactsAndTranslatingParts) {
    ASSERT_NO_FATAL_FAILURE(Install());
    auto document = Json::parse(Bytes(actions));
    document["schema"] = "luminumbra.actions.v2";
    for (auto& row : document["entries"]) {
        if (row.at("variant") == "upper") {
            row["pivots"][0]["motion"] = "rotate";
        }
        row["markers"][1]["name"] = "edge";
        row["markers"][2] = {{"kind", "hit"}, {"frame", 30}, {"name", "haft"}};
        for (const auto* id : {"slide", "trigger", "button"}) {
            row["pivots"].push_back({{"id", id},
                                     {"parent", "hinge"},
                                     {"point_m", {0, 0, 0}},
                                     {"axis", {0, 0, 1}},
                                     {"motion", "translate"},
                                     {"keys", {{0, 0}, {60, 0.02}}}});
        }
        row["tip"] = {{"point_m", {0, 0, 1}}, {"pivot", "button"}};
    }
    const auto& path = actions;
    Write(path, document);
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(path));
    Write(dir / kCharacterPackFile, pack);
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors)) << (errors.empty() ? "" : errors.front());
    const auto loaded = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(loaded, nullptr);
    Player player;
    player.Step(*loaded, 0, 0);
    player.Step(*loaded, 0.2f, 0.1f);
    player.Step(*loaded, 0.51f, 0.1f);
    const auto& frame = *player.play.Action();
    ASSERT_EQ(frame.count, 2u);
    EXPECT_EQ(frame.events[0].marker.name, "edge");
    EXPECT_EQ(frame.events[1].marker.name, "haft");
    EXPECT_FLOAT_EQ(frame.pivotDegrees[0], 10);
    EXPECT_FLOAT_EQ(frame.pivotMetres[3], 0.01f);
    const auto& tip = frame.clip->tip;
    if (!tip) {
        FAIL() << "Expected a tip on the button pivot";
    }
    EXPECT_EQ(tip->pivot, 3);
    player.input.stop = App::ActionStop::Cancel;
    player.Step(*loaded, 0.51f, 0);
    EXPECT_FLOAT_EQ(frame.pivotMetres[3], 0.01f);
    player.Step(*loaded, 0.51f, 0.1f);
    EXPECT_FLOAT_EQ(frame.pivotMetres[3], 0);
    for (auto& row : document["entries"]) {
        row["markers"][2]["name"] = "edge";
    }
    Write(path, document);
    EXPECT_THROW(
        (void)App::LoadBodyKit(
            manifest, body::Sha256Hex(Bytes(manifest)), path, body::Sha256Hex(Bytes(path))),
        std::invalid_argument);
}

TEST_F(CharacterActions, BoundsGrowingDocumentsAndAggregateDecodedCopies) {
    using Luminumbra::Filesystem::ReadExactImage;
    std::istringstream growing("dataextra");
    std::string bytes = "old";
    EXPECT_FALSE(ReadExactImage(growing, 4, bytes));
    EXPECT_EQ(growing.tellg(), std::streampos(4));
    EXPECT_EQ(bytes, "old");
    std::istringstream shortFile("dat");
    EXPECT_FALSE(ReadExactImage(shortFile, 4, bytes));
    std::istringstream exact("data");
    EXPECT_TRUE(ReadExactImage(exact, 4, bytes));
    EXPECT_EQ(bytes, "data");

    ASSERT_NO_FATAL_FAILURE(Install());
    const auto manifestHash = body::Sha256Hex(Bytes(manifest));
    const auto actionHash = body::Sha256Hex(Bytes(actions));
    anim::AnimDecodeBudget budget;
    const auto first = App::LoadBodyKit(manifest, manifestHash, actions, actionHash, &budget);
    ASSERT_NE(first.actions, nullptr);
    const auto charge = anim::kMaxDecodedClipBytes - budget.remaining;
    std::uint64_t oneCopy = 0;
    const auto account = [&](const App::BodyKitClip& clip) {
        oneCopy += sizeof(anim::AnimClipAsset);
        for (const auto& track : clip.clip->tracks) {
            oneCopy += sizeof(anim::AnimTrack) +
                       (track.times.size() + track.values.size()) * sizeof(float);
        }
    };
    for (const auto& entry : first.coreClips) {
        account(entry.second);
    }
    for (const auto& entry : first.clips) {
        account(entry);
    }
    ASSERT_GT(oneCopy, 0u);
    EXPECT_EQ(charge, 3 * oneCopy);
    budget.remaining = charge - 1;
    EXPECT_THROW((void)App::LoadBodyKit(manifest, manifestHash, actions, actionHash, &budget),
                 std::invalid_argument);
    EXPECT_EQ(budget.remaining, charge - 1);
    budget.remaining = charge;
    EXPECT_NO_THROW((void)App::LoadBodyKit(manifest, manifestHash, actions, actionHash, &budget));
    EXPECT_EQ(budget.remaining, 0u);

    // Oversized root_paths JSON entries must be refused before attempting to read them.
    auto brokenManifest = Json::parse(Bytes(manifest));
    brokenManifest["root_paths"].push_back(
        {{"file", "rig.root_path_1.json"},
         {"bytes", (1u << 20) + 1},
         {"sha256", std::string(64, 'a')},
         {"definition", {{"action_path", 1}, {"loop", false}, {"knots", {{0, 0, 0, 0, 0}}}}}});
    const auto oversizedManifest = dir / "oversized.body_rig.manifest.json";
    Write(oversizedManifest, brokenManifest);
    body::RigGeneration gen;
    body::RigError rigError;
    EXPECT_FALSE(body::VerifyRigGeneration(oversizedManifest, gen, rigError));
    EXPECT_EQ(rigError.rule, "generation.digest");
}

TEST_F(CharacterActions, MovingOverridesKeepGaitAndSupportsBitIdentical) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player active;
    Player base;
    base.motion.action = nullptr;
    active.input.allowFull = true;
    const auto bind = anim::MakeBindPose(figure->skeleton());
    auto response = bind;
    for (auto& joint : response.joints) {
        joint.translation[0] += 0.01f;
    }
    active.input.response = &response;
    active.input.reference = &bind;
    for (int i = 0; i < 120; ++i) {
        const float speed = i < 20 ? 0.0f : i < 50 ? 1.25f : i < 75 ? 3.6f : 6.0f;
        active.motion.speed = base.motion.speed = speed;
        active.motion.crouched = base.motion.crouched = i > 90;
        const float t = static_cast<float>(i) / 120.0f;
        active.Step(*figure, t, 1.0f / 120);
        base.Step(*figure, t, 1.0f / 120);
        ASSERT_NE(active.play.Action(), nullptr);
        const auto& frame = *active.play.Action();
        ASSERT_NE(frame.clip, nullptr);
        EXPECT_EQ(frame.clip->full, i < 20);
        EXPECT_NEAR(frame.frame, t * 60, 1e-5f);
        EXPECT_EQ(active.play.time, base.play.time);
        EXPECT_EQ(active.play.gait, base.play.gait);
        const auto hips = frame.clip->root;
        EXPECT_EQ(std::memcmp(active.pose.joints[hips].translation,
                              base.pose.joints[hips].translation,
                              3 * sizeof(float)),
                  0);
        if (i >= 20) {
            if (i == 20) {
                const auto& joints = figure->skeleton().joints;
                for (const auto* name :
                     {"hips", "thigh_l", "thigh_r", "shin_l", "shin_r", "foot_l", "foot_r"}) {
                    const auto joint = std::ranges::find(
                        joints, anim::HashJointName(name), &anim::SkeletonJoint::nameHash);
                    ASSERT_NE(joint, joints.end()) << name;
                    const auto at = static_cast<std::size_t>(joint - joints.begin());
                    EXPECT_EQ(frame.clip->mask.weights[at], 0.0f) << name;
                }
            }
            for (std::size_t j = 0; j < base.pose.joints.size(); ++j) {
                if (frame.clip->mask.weights[j] == 0) {
                    EXPECT_EQ(std::memcmp(&base.pose.joints[j],
                                          &active.pose.joints[j],
                                          sizeof(anim::JointPose)),
                              0)
                        << i << " joint " << j;
                }
            }
            const auto hand = frame.clip->grip.joint;
            EXPECT_NE(active.pose.joints[hand].rotation[1], base.pose.joints[hand].rotation[1]);
            EXPECT_NEAR(active.pose.joints[hand].translation[0] -
                            base.pose.joints[hand].translation[0],
                        0.01f,
                        1e-6f);
            if (i == 60) {
                const auto& weights = frame.clip->mask.weights;
                const auto found = std::ranges::find(weights, 0.25f);
                ASSERT_NE(found, weights.end());
                const auto spine = static_cast<std::size_t>(found - weights.begin());
                EXPECT_GT(active.pose.joints[spine].rotation[1], 0.1f);
                EXPECT_LT(active.pose.joints[spine].rotation[1], 0.15f);
            }
        } else if (i == 19) {
            EXPECT_NE(active.pose.joints[hips].rotation[1], base.pose.joints[hips].rotation[1]);
        }
    }
}

TEST_F(CharacterActions, BothStylesAndRigsDeliverIdenticalFramesAcrossRatesAndRewinds) {
    std::string authority;
    for (const bool helper : {false, true}) {
        for (const bool animated : {false, true}) {
            ASSERT_NO_FATAL_FAILURE(Install(animated, helper));
            const auto kit = App::LoadBodyKit(manifest,
                                              body::Sha256Hex(Bytes(manifest)),
                                              actions,
                                              body::Sha256Hex(Bytes(actions)));
            ASSERT_NE(kit.companion, nullptr);
            ASSERT_FALSE(kit.companion->authoritySha256.empty());
            if (authority.empty()) {
                authority = kit.companion->authoritySha256;
            }
            EXPECT_EQ(kit.companion->authoritySha256, authority);
            for (const int rate : {30, 60, 120, 240}) {
                Player player;
                std::vector<anim::ActionMarker> delivered;
                for (int i = 0; i <= rate; ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(rate);
                    player.Step(*figure, t, 1.0f / static_cast<float>(rate));
                    ASSERT_NE(player.play.Action(), nullptr);
                    const auto& frame = *player.play.Action();
                    ASSERT_NE(frame.clip, nullptr);
                    EXPECT_EQ(frame.clip->name, animated ? "expressive" : "swing");
                    for (const auto& event : frame.delivered()) {
                        delivered.push_back(event.marker);
                        EXPECT_EQ(event.sequence, 1u);
                    }
                    if (4 * i == rate) {
                        const auto hand = frame.clip->grip.joint;
                        const float expected = animated ? 0.1305262f : 0.2588190f;
                        EXPECT_NEAR(player.pose.joints[hand].rotation[1], expected, 0.001f);
                    }
                    if (i == rate / 2) {
                        EXPECT_FLOAT_EQ(frame.camera[0], 1);
                        EXPECT_FLOAT_EQ(frame.pivotDegrees[0], 10);
                        const auto hand = frame.clip->grip.joint;
                        EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
                    }
                }
                const std::vector<anim::ActionMarker> expected{{6, anim::ActionEvent::Sound},
                                                               {30, anim::ActionEvent::Hit},
                                                               {30, anim::ActionEvent::Flame},
                                                               {51, anim::ActionEvent::Link}};
                EXPECT_EQ(delivered, expected);
                player.Step(*figure, 0.05f, 0.001f);
                player.Step(*figure, 1, 0.5f);
                EXPECT_TRUE(player.play.Action()->delivered().empty());
            }
        }
    }
}

TEST_F(CharacterActions, OwnerAndVisitorHaveIndependentClocksAndAuthoritativeCustody) {
    ASSERT_NO_FATAL_FAILURE(Install());
    VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    const auto other = visitors.AcquireFigure({body::BodyKind::Avatar, 2, 1});
    ASSERT_EQ(other.get(), figure);
    Player visitor;
    visitor.Step(*other, 0.1f, 0);
    ASSERT_NE(visitor.play.Action(), nullptr);
    OwnBody own;
    auto view = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
    App::FigureAction input;
    input.current = {"tool", "chop", 4};
    App::FigureMotion motion;
    motion.action = &input;
    input.progress = 0.6f;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_FALSE(own.Action()->inHand);
    EXPECT_EQ(own.Action()->count, 3u);
    EXPECT_EQ(visitor.play.Action()->count, 1u);
    input.inHand = true;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    EXPECT_TRUE(own.Action()->inHand);
    EXPECT_EQ(own.Action()->count, 0u);
    visitor.Step(*other, 1, 0.1f);
    EXPECT_EQ(visitor.play.Action()->count, 2u);
    EXPECT_FLOAT_EQ(visitor.play.Action()->frame, 30);
    visitor.Step(*other, 1, 0.01f);
    EXPECT_EQ(visitor.play.Action()->count, 1u);
    input.inHand = false;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    EXPECT_FALSE(own.Action()->inHand);

    // Late-join snapshots explicitly suppress historical markers and still deliver later ones.
    OwnBody lateJoin;
    input.historical = true;
    input.progress = 0.6f;
    ASSERT_NE(lateJoin.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_NE(lateJoin.Action(), nullptr);
    EXPECT_EQ(lateJoin.Action()->count, 0u);
    EXPECT_NEAR(lateJoin.Action()->frame, 36.0f, 1e-5f);
    input.historical = false;
    input.progress = 0.9f;
    ASSERT_NE(lateJoin.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_EQ(lateJoin.Action()->count, 1u);
    EXPECT_EQ(lateJoin.Action()->events[0].marker.kind, anim::ActionEvent::Link);
}

TEST_F(CharacterActions, SnapshotRestorationDiscardsPendingCrossingsAndSuppressesSameSequence) {
    ASSERT_NO_FATAL_FAILURE(Install());
    // Restoring an existing sequence from 0.20 to 0.80 with historical=true must suppress
    // elapsed hit/flame markers even without a sequence change, then deliver later live markers.
    Player sameSeq;
    sameSeq.Step(*figure, 0.20f, 0.016f);
    ASSERT_EQ(sameSeq.play.Action()->count, 1u);
    EXPECT_EQ(sameSeq.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);
    sameSeq.input.historical = true;
    sameSeq.Step(*figure, 0.80f, 0.016f);
    EXPECT_EQ(sameSeq.play.Action()->count, 0u);
    EXPECT_NEAR(sameSeq.play.Action()->frame, 48.0f, 1e-5f);
    sameSeq.input.historical = false;
    sameSeq.Step(*figure, 0.90f, 0.016f);
    ASSERT_EQ(sameSeq.play.Action()->count, 1u);
    EXPECT_EQ(sameSeq.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);

    // Restoring across an outgoing sequence with previousProgress=1 must discard closing contacts.
    Player outgoingToNew;
    outgoingToNew.Step(*figure, 0.45f, 0.016f);
    ASSERT_EQ(outgoingToNew.play.Action()->count, 1u);
    outgoingToNew.input.current = {"tool", "recover", 2};
    outgoingToNew.input.previousProgress = 1.0f;
    outgoingToNew.input.historical = true;
    outgoingToNew.Step(*figure, 0.80f, 0.016f);
    EXPECT_EQ(outgoingToNew.play.Action()->count, 0u);
    ASSERT_NE(outgoingToNew.play.Action()->clip, nullptr);
    EXPECT_EQ(outgoingToNew.play.Action()->clip->name, "return");
    EXPECT_NEAR(outgoingToNew.play.Action()->frame, 48.0f, 1e-5f);
    outgoingToNew.input.previousProgress = -1.0f;
    outgoingToNew.input.historical = false;
    outgoingToNew.Step(*figure, 0.90f, 0.016f);
    ASSERT_EQ(outgoingToNew.play.Action()->count, 1u);
    EXPECT_EQ(outgoingToNew.play.Action()->events[0].sequence, 2u);
    EXPECT_EQ(outgoingToNew.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);

    // Restoring to idle with previousProgress=1 or after a held hit discards deferred markers too.
    Player outgoingToIdle;
    outgoingToIdle.Step(*figure, 1.0f, 0.016f);
    ASSERT_EQ(outgoingToIdle.play.Action()->count, 3u);
    outgoingToIdle.input.current = {};
    outgoingToIdle.input.previousProgress = 1.0f;
    outgoingToIdle.input.historical = true;
    outgoingToIdle.Step(*figure, 0.0f, 0.016f);
    EXPECT_EQ(outgoingToIdle.play.Action()->count, 0u);
    EXPECT_EQ(outgoingToIdle.play.Action()->clip, nullptr);
}

TEST_F(CharacterActions, FirstActionDeliversAllEventsEvenWhenFirstPictureStartsPastMarkers) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player firstHitch;
    firstHitch.Step(*figure, 0.12f, 0.033f);
    ASSERT_NE(firstHitch.play.Action(), nullptr);
    ASSERT_EQ(firstHitch.play.Action()->count, 1u);
    EXPECT_EQ(firstHitch.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);
    firstHitch.Step(*figure, 0.60f, 0.033f);
    ASSERT_EQ(firstHitch.play.Action()->count, 2u);
    EXPECT_EQ(firstHitch.play.Action()->events[0].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(firstHitch.play.Action()->events[1].marker.kind, anim::ActionEvent::Flame);
    EXPECT_FLOAT_EQ(firstHitch.play.Action()->frame, 30);
    firstHitch.Step(*figure, 0.90f, 0.033f);
    ASSERT_EQ(firstHitch.play.Action()->count, 1u);
    EXPECT_EQ(firstHitch.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);
    firstHitch.Step(*figure, 1.0f, 0.033f);
    EXPECT_EQ(firstHitch.play.Action()->count, 0u);

    Player deepFirst;
    deepFirst.Step(*figure, 0.60f, 0.05f);
    ASSERT_EQ(deepFirst.play.Action()->count, 3u);
    EXPECT_EQ(deepFirst.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);
    EXPECT_EQ(deepFirst.play.Action()->events[1].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(deepFirst.play.Action()->events[2].marker.kind, anim::ActionEvent::Flame);
    EXPECT_FLOAT_EQ(deepFirst.play.Action()->frame, 30);
}

TEST_F(CharacterActions, EvictionSuppressesElapsedEventsAcrossSameAndNewSequencesWithoutSnapping) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player visitor;
    visitor.Step(*figure, 0.60f, 0.1f);
    ASSERT_EQ(visitor.play.Action()->count, 3u);
    visitor.Step(*figure, 1.0f, 0.1f);
    ASSERT_EQ(visitor.play.Action()->count, 1u);

    // Idle while excluded never suppresses a fresh action arriving on the admission picture.
    App::FigureAction idle;
    visitor.play.cursor.ObserveExcluded(&idle, false);
    visitor.play.actions.reset();
    visitor.input.current = {"tool", "chop", 2};
    visitor.Step(*figure, 0.60f, 0.01f);
    ASSERT_NE(visitor.play.Action(), nullptr);
    ASSERT_EQ(visitor.play.Action()->count, 3u);
    EXPECT_EQ(visitor.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);
    EXPECT_EQ(visitor.play.Action()->events[1].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(visitor.play.Action()->events[2].marker.kind, anim::ActionEvent::Flame);

    // Excluded while sequence 5 reaches 0.80, then corrected back to 0.20 on readmission:
    // no contact replay when advancing past 0.50, while Link at 0.85 still fires.
    App::FigureAction excluded;
    excluded.current = {"tool", "chop", 5};
    excluded.progress = 0.80f;
    excluded.accepted = {"tool", "recover", 6};
    visitor.play.cursor.ObserveExcluded(&excluded, false);
    visitor.play.actions.reset();
    visitor.input.current = {"tool", "chop", 5};
    visitor.input.accepted = {};
    visitor.Step(*figure, 0.20f, 0.01f);
    ASSERT_NE(visitor.play.Action(), nullptr);
    EXPECT_EQ(visitor.play.Action()->count, 0u);
    visitor.Step(*figure, 0.60f, 0.01f);
    EXPECT_EQ(visitor.play.Action()->count, 0u);
    EXPECT_NEAR(visitor.play.Action()->frame, 36.0f, 1e-5f);
    visitor.Step(*figure, 0.90f, 0.01f);
    ASSERT_EQ(visitor.play.Action()->count, 1u);
    EXPECT_EQ(visitor.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);

    // Accepted sequence-only follow-up {"", "", 6} survived exclusion and fires fresh markers.
    visitor.input.current = {"", "", 6};
    visitor.Step(*figure, 0.60f, 0.01f);
    ASSERT_NE(visitor.play.Action(), nullptr);
    ASSERT_NE(visitor.play.Action()->clip, nullptr);
    EXPECT_EQ(visitor.play.Action()->clip->name, "return");
    EXPECT_EQ(visitor.play.Action()->count, 3u);

    // Excluded mid-sequence on sequence 7 and readmitted at 0.80: no replay, no contact snap.
    visitor.input.current = {"tool", "chop", 7};
    visitor.Step(*figure, 0.20f, 0.01f);
    ASSERT_EQ(visitor.play.Action()->count, 1u);
    excluded.current = {"tool", "chop", 7};
    excluded.progress = 0.80f;
    excluded.accepted = {};
    visitor.play.cursor.ObserveExcluded(&excluded, false);
    visitor.play.actions.reset();
    visitor.Step(*figure, 0.80f, 0.01f);
    EXPECT_EQ(visitor.play.Action()->count, 0u);
    EXPECT_NEAR(visitor.play.Action()->frame, 48.0f, 1e-5f);
    visitor.Step(*figure, 0.90f, 0.01f);
    ASSERT_EQ(visitor.play.Action()->count, 1u);
    EXPECT_EQ(visitor.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);
}

TEST_F(CharacterActions, OwnBodyResetSessionUnlocksNewWorldAndReconnectSequences) {
    ASSERT_NO_FATAL_FAILURE(Install());
    OwnBody own;
    auto view = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
    App::FigureAction input;
    input.current = {"tool", "chop", 25};
    input.progress = 0.60f;
    App::FigureMotion motion;
    motion.action = &input;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_NE(own.Action(), nullptr);
    ASSERT_EQ(own.Action()->count, 3u);

    // Leaving World A or reconnecting resets the action clock and releases World A's ActionSet.
    std::weak_ptr<const CharacterFigure> worldA = models.Acquire("fixture", CharacterRole::Player);
    own.ResetSession();
    models.Clear();
    EXPECT_TRUE(worldA.expired());

    // Entering World B starts fresh at sequence 1 and delivers every event once.
    ASSERT_NO_FATAL_FAILURE(Install());
    input.current = {"tool", "chop", 1};
    input.progress = 0.60f;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_NE(own.Action(), nullptr);
    ASSERT_NE(own.Action()->clip, nullptr);
    ASSERT_EQ(own.Action()->count, 3u);
    EXPECT_EQ(own.Action()->events[0].marker.kind, anim::ActionEvent::Sound);
    EXPECT_EQ(own.Action()->events[1].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(own.Action()->events[2].marker.kind, anim::ActionEvent::Flame);
    input.progress = 0.90f;
    ASSERT_NE(own.Dress(figure, view, motion, 0.016f), nullptr);
    ASSERT_EQ(own.Action()->count, 1u);
    EXPECT_EQ(own.Action()->events[0].marker.kind, anim::ActionEvent::Link);
}

TEST_F(CharacterActions, ReloadOnClosingFrameAndNullNextInputDeliverAllDeferredEvents) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    player.Step(*figure, 0.45f, 0.01f);
    ASSERT_EQ(player.play.Action()->count, 1u);
    EXPECT_EQ(player.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);

    // Reload pack on the exact picture the action closes past hit + flame + link.
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors));
    const auto reloaded = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(reloaded, nullptr);
    player.input.current = {};
    player.input.previousProgress = 1.0f;
    player.Step(*reloaded, 0.0f, 0.01f);
    ASSERT_NE(player.play.Action(), nullptr);
    ASSERT_EQ(player.play.Action()->count, 2u);
    EXPECT_EQ(player.play.Action()->events[0].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(player.play.Action()->events[1].marker.kind, anim::ActionEvent::Flame);
    EXPECT_FLOAT_EQ(player.play.Action()->frame, 30);

    // Passing null motion.action on the next picture still drains deferred post-hit markers.
    player.motion.action = nullptr;
    player.Step(*reloaded, 0.0f, 0.01f);
    ASSERT_NE(player.play.Action(), nullptr);
    ASSERT_EQ(player.play.Action()->count, 1u);
    EXPECT_EQ(player.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);
    EXPECT_EQ(player.play.Action()->clip, nullptr);

    // Explicit stop still cancels deferred post-hit markers instead of draining them.
    Player cancelled;
    cancelled.Step(*reloaded, 1.0f, 0.01f);
    ASSERT_EQ(cancelled.play.Action()->count, 3u);
    cancelled.input.stop = App::ActionStop::Cancel;
    cancelled.Step(*reloaded, 1.0f, 0.01f);
    EXPECT_EQ(cancelled.play.Action()->count, 0u);
}

TEST_F(CharacterActions, EditedMarkerReloadPreservesClosingContactsAndDeferredLinks) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto reloadWithEarlierSound = [&] {
        auto document = Json::parse(Bytes(actions));
        for (auto& row : document["entries"]) {
            auto& markers = row["markers"];
            markers.insert(markers.begin() + 1, Json{{"kind", "sound"}, {"frame", 15}});
        }
        Write(actions, document);
        auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
        pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(actions));
        Write(dir / kCharacterPackFile, pack);
        std::vector<std::string> errors;
        if (!models.ReloadPack(dir, errors)) {
            ADD_FAILURE() << (errors.empty() ? "reload failed" : errors.front());
            return std::shared_ptr<const CharacterFigure>();
        }
        return models.Acquire("fixture", CharacterRole::Player);
    };

    // Case 1: at progress 0.45, insert an earlier sound in the reloaded pack and close with
    // previousProgress=1.
    Player closing;
    closing.Step(*figure, 0.45f, 0.01f);
    ASSERT_EQ(closing.play.Action()->count, 1u);
    EXPECT_EQ(closing.play.Action()->events[0].marker.kind, anim::ActionEvent::Sound);

    // Case 2: hold hit at progress 1.0 (deferring Link), then reload with edited markers.
    Player deferred;
    deferred.Step(*figure, 1.0f, 0.01f);
    ASSERT_EQ(deferred.play.Action()->count, 3u);
    EXPECT_FLOAT_EQ(deferred.play.Action()->frame, 30.0f);

    const auto edited = reloadWithEarlierSound();
    ASSERT_NE(edited, nullptr);

    closing.input.current = {};
    closing.input.previousProgress = 1.0f;
    closing.Step(*edited, 0.0f, 0.01f);
    ASSERT_NE(closing.play.Action(), nullptr);
    ASSERT_EQ(closing.play.Action()->count, 2u);
    EXPECT_EQ(closing.play.Action()->events[0].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(closing.play.Action()->events[1].marker.kind, anim::ActionEvent::Flame);
    EXPECT_FLOAT_EQ(closing.play.Action()->frame, 30.0f);

    closing.motion.action = nullptr;
    closing.Step(*edited, 0.0f, 0.01f);
    ASSERT_NE(closing.play.Action(), nullptr);
    ASSERT_EQ(closing.play.Action()->count, 1u);
    EXPECT_EQ(closing.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);

    deferred.motion.action = nullptr;
    deferred.Step(*edited, 0.0f, 0.01f);
    ASSERT_NE(deferred.play.Action(), nullptr);
    ASSERT_EQ(deferred.play.Action()->count, 1u);
    EXPECT_EQ(deferred.play.Action()->events[0].marker.kind, anim::ActionEvent::Link);
}

TEST_F(CharacterActions, SingleAcceptedLinkSpansSkippedEventsAndHonoursStops) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    constexpr auto crossings = std::to_array<float>({0.05f, 0.7f, 0.7f, 0.8f});
    player.input.eventTimes = crossings;
    player.input.accepted = {"tool", "recover", 2};
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.6f, 0.1f);
    ASSERT_NE(player.play.actions, nullptr);
    EXPECT_EQ(player.play.Action()->count, 1u);
    player.input.accepted = {"tool", "chop", 3};
    player.Step(*figure, 0.4f, 0.01f);
    EXPECT_EQ(player.play.Action()->count, 0u);
    player.input.current = {"", "", 2};
    player.input.eventTimes = {};
    player.input.previousProgress = 1;
    player.input.accepted = {};
    player.Step(*figure, 0.2f, 0.3f);
    const auto& linked = *player.play.Action();
    ASSERT_NE(linked.clip, nullptr);
    EXPECT_EQ(linked.clip->name, "swing");
    EXPECT_FLOAT_EQ(linked.frame, 30);
    EXPECT_FLOAT_EQ(linked.camera[0], 1);
    EXPECT_FLOAT_EQ(linked.pivotDegrees[0], 10);
    EXPECT_NEAR(player.pose.joints[linked.clip->grip.joint].rotation[1], 0.5f, 1e-5f);
    ASSERT_EQ(linked.count, 2u);
    EXPECT_EQ(linked.events[0].sequence, 1u);
    EXPECT_EQ(linked.events[0].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(linked.events[1].marker.kind, anim::ActionEvent::Flame);
    player.input.previousProgress = -1;
    player.Step(*figure, 0.21f, 0.01f);
    ASSERT_NE(linked.clip, nullptr);
    EXPECT_EQ(linked.clip->name, "return");
    ASSERT_EQ(linked.count, 2u);
    EXPECT_EQ(linked.events[0].sequence, 1u);
    EXPECT_EQ(linked.events[0].marker.kind, anim::ActionEvent::Link);
    EXPECT_EQ(linked.events[1].sequence, 2u);
    EXPECT_EQ(linked.events[1].marker.kind, anim::ActionEvent::Sound);
    player.input.current = {"tool", "recover", 2};
    player.input.committed = true;
    player.input.stop = App::ActionStop::Cancel;
    player.Step(*figure, 0.25f, 0.01f);
    EXPECT_NE(linked.clip, nullptr);
    for (const auto reason : {App::ActionStop::Cancel,
                              App::ActionStop::Stun,
                              App::ActionStop::Traversal,
                              App::ActionStop::Death,
                              App::ActionStop::CustodyLost}) {
        player.input.stop = App::ActionStop::None;
        player.input.committed = reason != App::ActionStop::Cancel;
        player.input.accepted = {"tool", "chop", 3};
        player.Step(*figure, 0.3f, 0.01f);
        ASSERT_TRUE(player.play.cursor.HasQueued());
        player.input.stop = reason;
        player.input.inHand = true;
        player.Step(*figure, 0.4f, 0.01f);
        EXPECT_EQ(linked.clip, nullptr);
        EXPECT_FALSE(player.play.cursor.HasQueued());
        if (reason == App::ActionStop::CustodyLost) {
            EXPECT_FALSE(linked.inHand);
        }
    }
}

TEST_F(CharacterActions, DelayedCrossingRetimesContactEvenAcrossASecondCorrection) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    constexpr auto times = std::to_array<float>({0.1f, 0.7f, 0.7f, 0.9f});
    player.input.eventTimes = times;
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.69f, 0.1f);
    ASSERT_NE(player.play.Action(), nullptr);
    const auto& result = *player.play.Action();
    ASSERT_NE(result.clip, nullptr);
    EXPECT_LT(result.frame, 30);
    EXPECT_EQ(result.count, 1u);
    player.Step(*figure, 0.72f, 0.03f);
    EXPECT_FLOAT_EQ(result.frame, 30);
    EXPECT_FLOAT_EQ(result.camera[0], 1);
    EXPECT_FLOAT_EQ(result.pivotDegrees[0], 10);
    ASSERT_EQ(result.count, 2u);
    EXPECT_EQ(result.events[0].marker.kind, anim::ActionEvent::Hit);
    const auto hand = result.clip->grip.joint;
    EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
    player.Step(*figure, 0.72f, 0.01f);
    EXPECT_NEAR(result.frame, 32.1f, 1e-5f);
    EXPECT_EQ(result.count, 0u);
    player.Step(*figure, 0.65f, 0.01f);
    player.Step(*figure, 0.73f, 0.002f);
    EXPECT_EQ(result.count, 0u);
}

TEST_F(CharacterActions, WalkingAndCancellingKeepTheModelSpaceGripTipAndCurvesContinuous) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto bind = anim::MakeBindPose(figure->skeleton());
    for (const bool walk : {false, true}) {
        for (const bool cancel : {false, true}) {
            if (!walk && !cancel) {
                continue;
            }
            Player player;
            player.input.allowFull = true;
            const auto point = [&](float reach) {
                const auto frame = figure->HandFrame(player.pose);
                return glm::vec3(frame.value() * glm::vec4(0, 0, reach, 1));
            };
            constexpr float dt = 0.001f;
            player.Step(*figure, 0.4f - dt, 0);
            const auto before = point(1);
            player.Step(*figure, 0.4f, dt);
            const auto grip = point(0);
            const auto tip = point(1);
            const auto speed = (tip - before) / dt;
            const auto& frame = *player.play.Action();
            ASSERT_TRUE(frame.clip && frame.clip->full);
            const auto hips = frame.clip->root;
            ASSERT_GT(std::abs(player.pose.joints[hips].rotation[1]), 0.4f);
            ASSERT_NEAR(frame.pivotDegrees[0], 8, 1e-5f);
            ASSERT_NEAR(frame.camera[0], 0.8f, 1e-5f);
            player.motion.speed = walk ? 1.25f : 0;
            player.input.stop = cancel ? App::ActionStop::Cancel : App::ActionStop::None;
            player.Step(*figure, 0.4f, 0);
            if (walk) {
                EXPECT_LT(std::abs(player.pose.joints[hips].rotation[1]), 0.01f);
            }
            EXPECT_LT(glm::distance(point(0), grip), 2e-6f);
            EXPECT_LT(glm::distance(point(1), tip), 2e-6f);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            ASSERT_NE(frame.curveClip, nullptr);
            EXPECT_NEAR(frame.pivotDegrees[0], 8, 1e-5f);
            EXPECT_NEAR(frame.camera[0], 0.8f, 1e-5f);
            constexpr float step = 0.0001f;
            player.Step(*figure, 0.4f + step, step);
            EXPECT_LT(glm::distance((point(1) - tip) / step, speed), 0.3f);
            EXPECT_NEAR((frame.pivotDegrees[0] - 8) / step, 20, 0.5f);
            EXPECT_NEAR((frame.camera[0] - 0.8f) / step, 2, 0.05f);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            // Sample across the whole 80 ms transition and verify every bone length stays rigid.
            float elapsed = step;
            for (int sample = 1; sample <= 9; ++sample) {
                const float targetElapsed = static_cast<float>(sample) * 0.01f;
                const float delta = targetElapsed - elapsed;
                elapsed = targetElapsed;
                player.Step(*figure, 0.4f + elapsed, delta);
                AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            }
            EXPECT_EQ(player.play.actions->duration, 0);
            EXPECT_NEAR(frame.pivotDegrees[0], cancel ? 0 : 9.8f, 1e-5f);
            EXPECT_NEAR(frame.camera[0], cancel ? 0 : 0.98f, 1e-5f);
            EXPECT_GT(glm::distance(point(1), tip), 0.1f);
        }
    }
}

TEST_F(CharacterActions, MidBlendStartWalkingReleasesLowerBodyWithoutSnappingOrStretching) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto bind = anim::MakeBindPose(figure->skeleton());
    const auto point = [&](const anim::Pose& pose, float reach) {
        return glm::vec3(figure->HandFrame(pose).value() * glm::vec4(0, 0, reach, 1));
    };
    constexpr float step = 0.001f;
    constexpr float dt = 0.0001f;
    for (const float cut : {0.020f, 0.040f}) {
        SCOPED_TRACE(cut);
        Player player;
        player.input.allowFull = true;
        player.Step(*figure, 0.399f, 0);
        player.Step(*figure, 0.400f, step);
        const auto hips = player.play.Action()->clip->root;
        player.input.stop = App::ActionStop::Cancel;
        player.Step(*figure, 0.400f, 0);
        player.Step(*figure, 0.400f, cut - step);
        const auto previous = player.pose;
        player.Step(*figure, 0.400f, step);
        const auto gripAt = point(player.pose, 0);
        const auto tipAt = point(player.pose, 1);
        const auto frameSpeed = glm::distance(tipAt, point(previous, 1)) / step;
        ASSERT_GT(frameSpeed, 0.3f);
        // The tip travels on an arc. The whole frame gives its average speed, but
        // the chord estimates direction near mid-frame. Sample the last dt of the
        // joint motion to compare velocity vectors on either side of the cut.
        const auto before = anim::BlendPoses(previous, player.pose, 1.0f - dt / step);
        const auto incoming = (tipAt - point(before, 1)) / dt;
        ASSERT_GT(std::abs(player.pose.joints[hips].rotation[1]), 0.2f);

        // The pelvis returns to gait while the upper body carries the visible motion.
        player.motion.speed = 1.25f;
        player.Step(*figure, 0.400f, 0);
        EXPECT_LT(std::abs(player.pose.joints[hips].rotation[1]), 0.01f);
        EXPECT_LT(glm::distance(point(player.pose, 0), gripAt), 2e-6f);
        EXPECT_LT(glm::distance(point(player.pose, 1), tipAt), 2e-6f);
        AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
        player.Step(*figure, 0.400f, dt);
        const auto outgoing = (point(player.pose, 1) - tipAt) / dt;
        EXPECT_LT(std::abs(glm::length(outgoing) - frameSpeed), 0.3f);
        EXPECT_LT(glm::distance(outgoing, incoming), 0.3f);
        for (int i = 0; i < 9; ++i) {
            player.Step(*figure, 0.400f, 0.01f);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
        }
        EXPECT_EQ(player.play.actions->duration, 0);
    }
}

TEST_F(CharacterActions, FullToUpperAndCancelWhileWalkingKeepHeadAndOffHandContinuous) {
    Sources(false);
    const auto gltfPath = dir / "rig.gltf";
    auto asset = Json::parse(Bytes(gltfPath));
    const auto findNode = [&](const char* name) {
        std::size_t index = 0;
        for (const auto& node : asset.at("nodes")) {
            if (node.at("name") == name) {
                break;
            }
            ++index;
        }
        return index;
    };
    const auto headNode = findNode("head");
    const auto leftArmNode = findNode("upper_arm_l");
    ASSERT_LT(headNode, asset.at("nodes").size());
    ASSERT_LT(leftArmNode, asset.at("nodes").size());
    for (auto& clip : asset.at("animations")) {
        const auto name = clip.at("name").get<std::string>();
        if (name == "swing" || name == "expressive") {
            auto channel = clip.at("channels").back();
            channel["target"]["node"] = headNode;
            clip["channels"].push_back(channel);
            channel["target"]["node"] = leftArmNode;
            clip["channels"].push_back(channel);
        }
    }
    Write(gltfPath, asset);
    ASSERT_TRUE(Import());
    Json role = {
        {"kit", manifest.filename().string()},
        {"actions",
         {{"file", actions.filename().string()}, {"sha256", body::Sha256Hex(Bytes(actions))}}}};
    Json pack = {
        {"schema", kCharacterPackSchema},
        {"race", "fixture"},
        {"action_style", "realistic"},
        {"clip_speeds_m_s", {{"walk", 1.25}, {"jog", 3.6}, {"run", 6}, {"crouch_walk", 1.8}}},
        {"roles", {{"player", role}}}};
    Write(dir / kCharacterPackFile, pack);
    models.Clear();
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(dir, {}, errors)) << (errors.empty() ? "" : errors.front());
    const auto loaded = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(loaded, nullptr);
    const auto& skeleton = loaded->skeleton();
    const auto bind = anim::MakeBindPose(skeleton);
    const auto hips = FindJoint(skeleton, "hips");
    const auto head = FindJoint(skeleton, "head");
    const auto upperArmL = FindJoint(skeleton, "upper_arm_l");
    const auto handL = FindJoint(skeleton, "hand_l");

    for (const bool cancel : {false, true}) {
        Player player;
        player.input.allowFull = true;
        const auto tip = [&] {
            return glm::vec3(loaded->HandFrame(player.pose).value() * glm::vec4(0, 0, 1, 1));
        };
        constexpr float dt = 0.001f;
        player.Step(*loaded, 0.4f - dt, 0);
        const auto headBefore = JointForward(skeleton, player.pose, head);
        const auto armBefore = JointForward(skeleton, player.pose, upperArmL);
        const auto handLBefore = JointPosition(skeleton, player.pose, handL);
        const auto tipBefore = tip();
        player.Step(*loaded, 0.4f, dt);
        ASSERT_GT(std::abs(player.pose.joints[head].rotation[1]), 0.3f);
        ASSERT_GT(std::abs(player.pose.joints[upperArmL].rotation[1]), 0.3f);
        const auto headAt = JointForward(skeleton, player.pose, head);
        const auto armAt = JointForward(skeleton, player.pose, upperArmL);
        const auto handLAt = JointPosition(skeleton, player.pose, handL);
        const auto tipAt = tip();
        const auto headSpeed = (headAt - headBefore) / dt;
        const auto armSpeed = (armAt - armBefore) / dt;
        const auto handLSpeed = (handLAt - handLBefore) / dt;
        const auto tipSpeed = (tipAt - tipBefore) / dt;

        player.motion.speed = 1.25f;
        player.input.stop = cancel ? App::ActionStop::Cancel : App::ActionStop::None;
        player.Step(*loaded, 0.4f, 0);
        EXPECT_LT(std::abs(player.pose.joints[hips].rotation[1]), 0.01f);
        EXPECT_LT(glm::distance(JointForward(skeleton, player.pose, head), headAt), 2e-5f);
        EXPECT_LT(glm::distance(JointForward(skeleton, player.pose, upperArmL), armAt), 2e-5f);
        EXPECT_LT(glm::distance(JointPosition(skeleton, player.pose, handL), handLAt), 2e-5f);
        EXPECT_LT(glm::distance(tip(), tipAt), 2e-5f);
        AssertBoneLengthsConstant(skeleton, bind, player.pose);

        constexpr float step = 0.0001f;
        player.Step(*loaded, 0.4f + step, step);
        EXPECT_LT(
            glm::distance((JointForward(skeleton, player.pose, head) - headAt) / step, headSpeed),
            0.3f);
        EXPECT_LT(glm::distance((JointForward(skeleton, player.pose, upperArmL) - armAt) / step,
                                armSpeed),
                  0.3f);
        EXPECT_LT(glm::distance((JointPosition(skeleton, player.pose, handL) - handLAt) / step,
                                handLSpeed),
                  0.3f);
        EXPECT_LT(glm::distance((tip() - tipAt) / step, tipSpeed), 0.3f);
        AssertBoneLengthsConstant(skeleton, bind, player.pose);

        for (int i = 1; i <= 9; ++i) {
            player.Step(*loaded, 0.4f + static_cast<float>(i) * 0.01f, 0.01f);
            AssertBoneLengthsConstant(skeleton, bind, player.pose);
        }
        EXPECT_EQ(player.play.actions->duration, 0);
        EXPECT_LT(std::abs(player.pose.joints[head].rotation[1]), 1e-4f);
        EXPECT_LT(std::abs(player.pose.joints[upperArmL].rotation[1]), 1e-4f);
    }
}

TEST_F(CharacterActions, TiltedPelvisPitchAndRollTransitionsKeepGripAndHandsContinuous) {
    for (const int axis : {0, 2}) {
        SCOPED_TRACE(axis == 0 ? "pitch" : "roll");
        Luminumbra::BodyKitFixture::WriteTiltedActionSources(dir, axis);
        Write(dir / "rig.actions_source.json", Actions());
        ASSERT_TRUE(Import());
        Json role = {
            {"kit", manifest.filename().string()},
            {"actions",
             {{"file", actions.filename().string()}, {"sha256", body::Sha256Hex(Bytes(actions))}}}};
        Json pack = {
            {"schema", kCharacterPackSchema},
            {"race", "fixture"},
            {"action_style", "realistic"},
            {"clip_speeds_m_s", {{"walk", 1.25}, {"jog", 3.6}, {"run", 6}, {"crouch_walk", 1.8}}},
            {"roles", {{"player", role}}}};
        Write(dir / kCharacterPackFile, pack);
        models.Clear();
        std::vector<std::string> errors;
        ASSERT_TRUE(models.LoadPack(dir, {}, errors)) << (errors.empty() ? "" : errors.front());
        const auto loaded = models.Acquire("fixture", CharacterRole::Player);
        ASSERT_NE(loaded, nullptr);
        const auto& skeleton = loaded->skeleton();
        const auto bind = anim::MakeBindPose(skeleton);
        const auto hips = FindJoint(skeleton, "hips");
        const auto spine = FindJoint(skeleton, "spine");
        const auto head = FindJoint(skeleton, "head");
        const auto handL = FindJoint(skeleton, "hand_l");

        for (const bool cancel : {false, true}) {
            SCOPED_TRACE(cancel ? "cancel" : "upper");
            Player player;
            player.input.allowFull = true;
            const auto gripPoint = [&](float reach) {
                return glm::vec3(loaded->HandFrame(player.pose).value() *
                                 glm::vec4(0, 0, reach, 1));
            };
            constexpr float dt = 0.001f;
            player.Step(*loaded, 0.4f - dt, 0);
            const auto spineBefore = JointPosition(skeleton, player.pose, spine);
            const auto handLBefore = JointPosition(skeleton, player.pose, handL);
            const auto gripBefore = gripPoint(0);
            const auto tipBefore = gripPoint(1);
            player.Step(*loaded, 0.4f, dt);
            // Confirm pelvis is tilted ~30 degrees before the cut.
            ASSERT_GT(std::abs(player.pose.joints[hips].rotation[axis]), 0.25f);
            const auto spineAt = JointPosition(skeleton, player.pose, spine);
            const auto headAt = JointPosition(skeleton, player.pose, head);
            const auto handLAt = JointPosition(skeleton, player.pose, handL);
            const auto gripAt = gripPoint(0);
            const auto tipAt = gripPoint(1);
            const auto spineSpeed = (spineAt - spineBefore) / dt;
            const auto handLSpeed = (handLAt - handLBefore) / dt;
            const auto gripSpeed = (gripAt - gripBefore) / dt;
            const auto tipSpeed = (tipAt - tipBefore) / dt;

            // Start walking so pelvis snaps immediately back to gait while upper body fades.
            player.motion.speed = 1.25f;
            player.input.stop = cancel ? App::ActionStop::Cancel : App::ActionStop::None;
            player.Step(*loaded, 0.4f, 0);
            EXPECT_LT(std::abs(player.pose.joints[hips].rotation[axis]), 0.01f);
            EXPECT_LT(glm::distance(JointPosition(skeleton, player.pose, spine), spineAt), 2e-5f);
            EXPECT_LT(glm::distance(JointPosition(skeleton, player.pose, head), headAt), 2e-5f);
            EXPECT_LT(glm::distance(JointPosition(skeleton, player.pose, handL), handLAt), 2e-5f);
            EXPECT_LT(glm::distance(gripPoint(0), gripAt), 2e-5f);
            EXPECT_LT(glm::distance(gripPoint(1), tipAt), 2e-5f);
            AssertBoneLengthsConstant(skeleton, bind, player.pose);

            constexpr float step = 0.0001f;
            player.Step(*loaded, 0.4f + step, step);
            EXPECT_LT(glm::distance((JointPosition(skeleton, player.pose, spine) - spineAt) / step,
                                    spineSpeed),
                      0.3f);
            EXPECT_LT(glm::distance((JointPosition(skeleton, player.pose, handL) - handLAt) / step,
                                    handLSpeed),
                      0.3f);
            EXPECT_LT(glm::distance((gripPoint(0) - gripAt) / step, gripSpeed), 0.3f);
            EXPECT_LT(glm::distance((gripPoint(1) - tipAt) / step, tipSpeed), 0.3f);
            AssertBoneLengthsConstant(skeleton, bind, player.pose);

            for (int i = 1; i <= 9; ++i) {
                player.Step(*loaded, 0.4f + static_cast<float>(i) * 0.01f, 0.01f);
                AssertBoneLengthsConstant(skeleton, bind, player.pose);
            }
            EXPECT_EQ(player.play.actions->duration, 0);
        }
    }
}

TEST_F(CharacterActions, CurveTransitionsIsolateUnrelatedPivotsAndClampCameraAndStops) {
    ASSERT_NO_FATAL_FAILURE(Install());
    auto document = Json::parse(Bytes(actions));
    document["schema"] = "luminumbra.actions.v2";
    for (auto& row : document["entries"]) {
        row["tip"] = {{"point_m", {0, 0, 0.5}}, {"pivot", nullptr}};
        if (row.at("action") == "chop") {
            row["item"] = "winch";
            row["action"] = "crank";
            row["camera"] = {{0, 0, 0, 0}, {2, 2, 0, 1.5}, {60, 2, 0, 1.5}};
            row["pivots"] = {{{"id", "crank"},
                              {"parent", nullptr},
                              {"axis", {0, 0, 1}},
                              {"point_m", {0, 0.1, 0}},
                              {"motion", "rotate"},
                              {"keys", {{0, 0}, {30, 90}, {60, 90}}}},
                             {{"id", "slide"},
                              {"parent", nullptr},
                              {"axis", {0, 0, 1}},
                              {"point_m", {0, 0, 0}},
                              {"motion", "translate"},
                              {"keys", {{0, 0}, {2, 0.02}, {60, 0.02}}}}};
        } else {
            row["item"] = "oar";
            row["action"] = "row";
            row["camera"] = {{0, 0, 0, 0}, {60, 0, 0, 0}};
            row["pivots"] = {{{"id", "paddle"},
                              {"parent", nullptr},
                              {"axis", {0, 0, 1}},
                              {"point_m", {0, 0.1, 0}},
                              {"motion", "rotate"},
                              {"keys", {{0, 0}, {60, 10}}}}};
        }
    }
    Write(actions, document);
    auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
    pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(actions));
    Write(dir / kCharacterPackFile, pack);
    std::vector<std::string> errors;
    ASSERT_TRUE(models.ReloadPack(dir, errors)) << (errors.empty() ? "" : errors.front());
    const auto loaded = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(loaded, nullptr);

    // Interrupting across unrelated items/pivots must never bleed crank's 90 degrees into paddle.
    Player swap;
    swap.input.current = {"winch", "crank", 1};
    swap.Step(*loaded, 0.49f, 0);
    swap.Step(*loaded, 0.50f, 0.01f);
    ASSERT_NEAR(swap.play.Action()->pivotDegrees[0], 90.0f, 1e-4f);
    ASSERT_NEAR(swap.play.Action()->pivotMetres[1], 0.02f, 1e-5f);
    swap.input.current = {"oar", "row", 2};
    swap.Step(*loaded, 0.0f, 0);
    EXPECT_NEAR(swap.play.Action()->pivotDegrees[0], 0.0f, 1e-5f);
    EXPECT_NEAR(swap.play.Action()->pivotMetres[1], 0.0f, 1e-5f);
    swap.Step(*loaded, 0.02f, 0.02f);
    EXPECT_NEAR(swap.play.Action()->pivotDegrees[0], 0.2f, 1e-4f);
    EXPECT_NEAR(swap.play.Action()->pivotMetres[1], 0.0f, 1e-5f);

    // Cancelling at peak velocity must never overshoot camera limits or mechanical stops.
    Player fast;
    fast.input.current = {"winch", "crank", 1};
    fast.Step(*loaded, 1.0f / 60.0f, 0);
    fast.Step(*loaded, 2.0f / 60.0f, 1.0f / 60.0f);
    ASSERT_NEAR(fast.play.Action()->camera[0], 2.0f, 1e-4f);
    ASSERT_NEAR(fast.play.Action()->camera[2], 1.5f, 1e-4f);
    ASSERT_NEAR(fast.play.Action()->pivotMetres[1], 0.02f, 1e-5f);
    fast.input.stop = App::ActionStop::Cancel;
    for (int i = 0; i <= 16; ++i) {
        fast.Step(*loaded, 2.0f / 60.0f, i ? 0.005f : 0.0f);
        const auto& frame = *fast.play.Action();
        EXPECT_LE(std::abs(frame.camera[0]), 2.0f + 1e-5f) << i;
        EXPECT_LE(std::abs(frame.camera[1]), 2.0f + 1e-5f) << i;
        EXPECT_LE(std::abs(frame.camera[2]), 1.5f + 1e-5f) << i;
        EXPECT_GE(frame.pivotMetres[1], -1e-6f) << i;
        EXPECT_LE(frame.pivotMetres[1], 0.02f + 1e-6f) << i;
    }

    // Nonzero mechanical stops [10 mm, 20 mm] must never dip below 10 mm during an interruption
    // between two matching actions on the same item, while cancelling still returns to rest (0).
    for (auto& row : document["entries"]) {
        row["item"] = "winch";
        if (row.at("action") == "crank") {
            row["pivots"] = {{{"id", "slide"},
                              {"parent", nullptr},
                              {"axis", {0, 0, 1}},
                              {"point_m", {0, 0, 0}},
                              {"motion", "translate"},
                              {"keys", {{0, 0.02}, {2, 0.01}, {60, 0.01}}}}};
        } else {
            row["action"] = "hold";
            row["pivots"] = {{{"id", "slide"},
                              {"parent", nullptr},
                              {"axis", {0, 0, 1}},
                              {"point_m", {0, 0, 0}},
                              {"motion", "translate"},
                              {"keys", {{0, 0.01}, {60, 0.02}}}}};
        }
    }
    Write(actions, document);
    pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(actions));
    Write(dir / kCharacterPackFile, pack);
    errors.clear();
    ASSERT_TRUE(models.ReloadPack(dir, errors)) << (errors.empty() ? "" : errors.front());
    const auto nonzero = models.Acquire("fixture", CharacterRole::Player);
    ASSERT_NE(nonzero, nullptr);
    const auto* crankClip =
        nonzero->Actions()->Find("winch", "crank", anim::ActionStyle::Realistic, false);
    ASSERT_NE(crankClip, nullptr);
    ASSERT_EQ(crankClip->pivots.size(), 1u);
    EXPECT_FLOAT_EQ(crankClip->pivots[0].minValue, 0.01f);
    EXPECT_FLOAT_EQ(crankClip->pivots[0].maxValue, 0.02f);

    Player stopCheck;
    stopCheck.input.current = {"winch", "crank", 1};
    stopCheck.Step(*nonzero, 1.0f / 60.0f, 0);
    stopCheck.Step(*nonzero, 2.0f / 60.0f, 1.0f / 60.0f);
    ASSERT_NEAR(stopCheck.play.Action()->pivotMetres[0], 0.01f, 1e-6f);
    stopCheck.input.current = {"winch", "hold", 2};
    for (int i = 0; i <= 16; ++i) {
        stopCheck.Step(*nonzero, static_cast<float>(i) * 0.005f, i ? 0.005f : 0.0f);
        const float value = stopCheck.play.Action()->pivotMetres[0];
        EXPECT_GE(value, 0.01f - 1e-6f) << i;
        EXPECT_LE(value, 0.02f + 1e-6f) << i;
    }
    stopCheck.input.stop = App::ActionStop::Cancel;
    stopCheck.Step(*nonzero, 0.08f, 0.0f);
    stopCheck.Step(*nonzero, 0.08f, 0.1f);
    EXPECT_NEAR(stopCheck.play.Action()->pivotMetres[0], 0.0f, 1e-6f);
}

TEST_F(CharacterActions, InterruptingAfterHeldContactCatchUpProducesNoVelocitySpike) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto bind = anim::MakeBindPose(figure->skeleton());
    Player player;
    const auto tip = [&] {
        return glm::vec3(figure->HandFrame(player.pose).value() * glm::vec4(0, 0, 1, 1));
    };
    player.Step(*figure, 0.45f, 0.01f);
    player.Step(*figure, 0.60f, 0.15f);
    ASSERT_FLOAT_EQ(player.play.Action()->frame, 30.0f);
    ASSERT_EQ(player.play.Action()->count, 2u);
    // 240 Hz catch-up picture jumps from held contact frame 30 to frame 36.24.
    player.Step(*figure, 0.604f, 0.004f);
    ASSERT_NEAR(player.play.Action()->frame, 36.24f, 1e-4f);
    const auto tipAt = tip();
    const float pivotAt = player.play.Action()->pivotDegrees[0];
    const float cameraAt = player.play.Action()->camera[0];

    player.input.stop = App::ActionStop::Cancel;
    player.Step(*figure, 0.604f, 0);
    EXPECT_LT(glm::distance(tip(), tipAt), 2e-6f);
    EXPECT_NEAR(player.play.Action()->pivotDegrees[0], pivotAt, 1e-5f);
    EXPECT_NEAR(player.play.Action()->camera[0], cameraAt, 1e-5f);
    constexpr float dt = 0.0001f;
    player.Step(*figure, 0.604f, dt);
    EXPECT_LT(glm::distance(tip(), tipAt) / dt, 1.0f);
    EXPECT_LT(std::abs(player.play.Action()->pivotDegrees[0] - pivotAt) / dt, 5.0f);
    EXPECT_LT(std::abs(player.play.Action()->camera[0] - cameraAt) / dt, 2.0f);
    for (int i = 0; i < 9; ++i) {
        player.Step(*figure, 0.604f, 0.01f);
        AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
    }
}

TEST_F(CharacterActions, StartingToWalkOnAnAlreadyDisplayedHitKeepsTheGrip) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    player.input.allowFull = true;
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.5f, 0.5f);
    const auto& frame = *player.play.Action();
    ASSERT_TRUE(frame.clip && frame.clip->full);
    ASSERT_EQ(frame.count, 3u);
    const auto tip = [&] {
        return glm::vec3(figure->HandFrame(player.pose).value() * glm::vec4(0, 0, 1, 1));
    };
    const auto planted = tip();
    player.motion.speed = 1.25f;
    player.Step(*figure, 0.5f, 0);
    ASSERT_TRUE(frame.clip && !frame.clip->full);
    EXPECT_EQ(frame.count, 0u);
    EXPECT_LT(glm::distance(tip(), planted), 2e-6f);
    player.Step(*figure, 0.5f, 0.1f);
    EXPECT_GT(glm::distance(tip(), planted), 0.1f);
}

TEST_F(CharacterActions, InterruptionsCarryPoseAndAngularSpeedEvenInsideABlend) {
    ASSERT_NO_FATAL_FAILURE(Install());
    const auto bind = anim::MakeBindPose(figure->skeleton());
    constexpr float dt = 0.0001f;
    for (const float cut : {0.08f, 0.35f, 0.5f, 0.75f, 0.99f}) {
        SCOPED_TRACE(cut);
        Player player;
        ASSERT_NO_FATAL_FAILURE(player.StartAt(*figure, cut - dt));
        const auto hand = player.play.Action()->clip->grip.joint;
        const auto angle = [&] {
            const auto frame = figure->HandFrame(player.pose).value();
            return std::atan2(frame[2].x, frame[2].z);
        };
        const auto delta = [&](float from) {
            return std::remainder(angle() - from, 2 * std::numbers::pi_v<float>);
        };
        float before = angle();
        player.Step(*figure, cut, dt);
        for (int i = 0; i < 2; ++i) {
            const float at = angle();
            const float speed = delta(before) / dt;
            EXPECT_GT(std::abs(speed), 0.1f);
            player.input.current = {
                "tool", i == 0 ? "recover" : "chop", static_cast<std::uint64_t>(2 + i)};
            player.Step(*figure, 0, 0);
            EXPECT_NEAR(delta(at), 0, 1e-6f);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            player.Step(*figure, dt, dt);
            EXPECT_NEAR(delta(at) / dt, speed, 0.2f);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            player.Step(*figure, 0.02f, 0.02f - dt);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
            before = angle();
            player.Step(*figure, 0.02f + dt, dt);
            AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
        }
        player.Step(*figure, 0.06f, 0.04f - dt);
        AssertBoneLengthsConstant(figure->skeleton(), bind, player.pose);
        player.Step(*figure, 0.5f, 0.1f);
        EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
        EXPECT_EQ(player.play.actions->duration, 0);
    }
}

TEST_F(CharacterActions, CarryDoesNotReverseWhenTheTargetPassesAHalfTurn) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    ASSERT_NO_FATAL_FAILURE(player.StartAt(*figure, 0.98f));
    player.Step(*figure, 0.99f, 0.01f);
    ASSERT_NE(player.play.Action(), nullptr);
    ASSERT_NE(player.play.Action()->clip, nullptr);
    const auto hand = player.play.Action()->clip->grip.joint;
    player.input.current = {"tool", "recover", 2};
    auto previous = player.pose.joints[hand];
    for (int i = 0; i <= 80; ++i) {
        player.Step(*figure, static_cast<float>(i) / 1000, i ? 0.001f : 0.0f);
        const auto& now = player.pose.joints[hand];
        const float dot =
            previous.rotation[1] * now.rotation[1] + previous.rotation[3] * now.rotation[3];
        EXPECT_GT(std::abs(dot), 0.999f) << i;
        previous = now;
    }
}

TEST_F(CharacterActions, CancelCarriesTheVelocityOfTheVisibleAdditiveResponse) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    const auto bind = anim::MakeBindPose(figure->skeleton());
    auto response = bind;
    player.input.reference = &bind;
    player.input.response = &response;
    player.Step(*figure, 0.2f, 0);
    ASSERT_NE(player.play.Action(), nullptr);
    ASSERT_NE(player.play.Action()->clip, nullptr);
    const auto hand = player.play.Action()->clip->grip.joint;
    const auto point = [&] {
        return glm::vec3(figure->HandFrame(player.pose).value()[3]);
    };
    const auto before = point();
    response.joints[hand].translation[0] += 0.002f;
    player.Step(*figure, 0.21f, 0.01f);
    const auto at = point();
    const auto velocity = (at - before) / 0.01f;
    EXPECT_GT(glm::length(velocity), 0.1f);
    player.input.stop = App::ActionStop::Stun;
    player.Step(*figure, 0.21f, 0);
    EXPECT_LT(glm::distance(point(), at), 1e-6f);
    player.Step(*figure, 0.21f, 0.0001f);
    EXPECT_LT(glm::distance((point() - at) / 0.0001f, velocity), 0.02f);
    player.Step(*figure, 0.21f, 0.1f);
    EXPECT_FLOAT_EQ(player.pose.joints[hand].translation[0], bind.joints[hand].translation[0]);
}

TEST_F(CharacterActions, DenseReadbackRejectsSubframeDriftAndTightensTheHitTolerance) {
    anim::Skeleton skeleton;
    skeleton.joints.resize(2);
    skeleton.joints[0].nameHash = 1;
    skeleton.joints[1].nameHash = 2;
    skeleton.joints[1].parentIndex = 0;
    skeleton.joints[1].bindPose.translation[2] = 0.3f;
    auto clip = std::make_shared<anim::AnimationClip>();
    clip->duration = 1;
    anim::ActionClip row;
    row.clip = clip;
    row.rate = 59;
    row.last = 59;
    row.mask.weights = {1, 1};
    row.grip.offset = {0, 0, 0.4f};
    row.markers.push_back({17, anim::ActionEvent::Hit});
    auto decoded = *clip;
    anim::ClipTrack offset;
    offset.jointNameHash = 2; // distal finger, not the grip
    offset.targetType = anim::AnimTargetType::Translation;
    offset.interpolation = anim::AnimInterpolation::Linear;
    offset.times = {0, 17.0f / 59, 1};
    offset.componentCount = 3;
    offset.values = {0, 0, 0.3f, 0.00049f, 0, 0.3f, 0, 0, 0.3f};
    decoded.tracks.push_back(offset);
    using Luminumbra::Authoring::ActionAccuracy;
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded, 1));
    auto& track = decoded.tracks.front();
    track.values[3] = 0.00051f;
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1));
    track.times[1] = 0.65f;
    track.values[3] = 0.00099f;
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded, 1));
    track.values[3] = 0.00101f;
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1));
    track.times = {0, 1.0f / 60};
    track.interpolation = anim::AnimInterpolation::CubicSpline;
    track.values = {0, 0, 0, 0, 0, 0.3f, 0.3f, 0, 0, -0.3f, 0, 0, 0, 0, 0.3f, 0, 0, 0};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1)) << "only the middle of the arc drifts";
    track.targetType = anim::AnimTargetType::Rotation;
    track.componentCount = 4;
    track.interpolation = anim::AnimInterpolation::Linear;
    track.values = {0, 0, 0, 1, 0, 0.0023f, 0, 0.9999974f};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1)) << "rotation exceeds a quarter degree";
    track.jointNameHash = 1;
    track.times = {0, 1};
    // A small rotation can move the socket too far while the finger is still in bounds.
    track.values = {0, 0, 0, 1, 0, 0.0015f, 0, 0.99999887f};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1));
    row.grip.offset = {};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1)) << "one metre legacy reach";
    row.tip = anim::ActionTip{{0, 0, 1}, -1};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1)) << "three millimetres at the blade";
    row.tip->point = {0, 1, 0};
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded, 1)) << "tip on the rotation axis";
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 2)) << "scaled distal finger";
    track.values = {0, 0, 0, 1, 0, -0.8660254f, 0, -0.5f};
    // Halfway round a fast 120 degree turn the finger is still 30 cm from the pivot.
    const auto mid = anim::SamplePose(skeleton, decoded, 0.5f);
    std::array<float, 16> matrix{};
    ASSERT_TRUE(anim::ComputeJointMatrix(skeleton, mid, 1, matrix.data()));
    EXPECT_NEAR(matrix[12], 0.25980762f, 1e-4f);
    EXPECT_NEAR(matrix[14], 0.15f, 1e-4f);
    track.interpolation = anim::AnimInterpolation::CubicSpline;
    track.values = {0, 0, 0, 0, 0, 0,          0, 1,    0, 0, 0, 0,
                    0, 0, 0, 0, 0, 0.8660254f, 0, 0.5f, 0, 0, 0, 0};
    const auto cubic = anim::SamplePose(skeleton, decoded, 0.5f);
    EXPECT_NEAR(cubic.joints.front().rotation[1], 0.5f, 1e-5f);
}

TEST_F(CharacterActions, ReadbackChecksAKeyThatTheDenseGridStepsOver) {
    anim::Skeleton skeleton;
    skeleton.joints.resize(2);
    skeleton.joints[0].nameHash = 1;
    skeleton.joints[1].nameHash = 2;
    skeleton.joints[1].parentIndex = 0;
    skeleton.joints[1].bindPose.translation[2] = 0.3f;
    auto clip = std::make_shared<anim::AnimationClip>();
    clip->duration = 1;
    anim::ActionClip row;
    row.clip = clip;
    row.rate = 59;
    row.last = 59;
    row.mask.weights = {1, 1};
    auto decoded = *clip;
    anim::ClipTrack spike;
    spike.jointNameHash = 2;
    spike.targetType = anim::AnimTargetType::Translation;
    spike.interpolation = anim::AnimInterpolation::Linear;
    // A 0.6 ms excursion between the 480 Hz samples at 0.5 s and 0.50208 s.
    spike.times = {0, 0.5f, 0.5003f, 0.5006f, 1};
    spike.componentCount = 3;
    const auto bump = [&](float x) {
        spike.values = {0, 0, 0.3f, 0, 0, 0.3f, x, 0, 0.3f, 0, 0, 0.3f, 0, 0, 0.3f};
        decoded.tracks = {spike};
    };
    using Luminumbra::Authoring::ActionAccuracy;
    bump(0.0009f);
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded, 1)) << "inside the one millimetre limit";
    bump(0.002f);
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded, 1)) << "no grid sample lands on the key";
}

TEST_F(CharacterActions, CompactIdentityRefusesAnIdLongerThanAdmissionInsteadOfCuttingIt) {
    const std::string longest(anim::kMaxActionIdBytes, 'a');
    const std::string tooLong = longest + "b"; // shares its first 32 bytes with `longest`
    App::CompactActionName name;
    ASSERT_TRUE(name.Assign(longest));
    EXPECT_EQ(name.View(), longest);
    EXPECT_FALSE(name.Assign(tooLong));
    EXPECT_TRUE(name.Empty()) << "a refused id leaves no prefix that could match another id";
    App::CompactActionIdentity good;
    good.Assign("tool", longest, 7);
    ASSERT_TRUE(good.Valid());
    App::CompactActionIdentity refused;
    refused.Assign("tool", tooLong, 7);
    EXPECT_FALSE(refused.Valid());
    EXPECT_FALSE(refused.action == good.action);
    refused.Assign(tooLong, "chop", 7);
    EXPECT_FALSE(refused.Valid());
}

TEST_F(CharacterActions, ChecksScaledFinalHandAndArticulatedTipAfterGameplayMasking) {
    using Luminumbra::Authoring::ActionAccuracy;
    anim::Skeleton skeleton;
    skeleton.joints.resize(2);
    skeleton.joints[0].nameHash = 1;
    skeleton.joints[1].nameHash = 2;
    skeleton.joints[1].parentIndex = 0;
    auto original = std::make_shared<anim::AnimationClip>();
    original->duration = 1;
    anim::ActionClip row;
    row.clip = original;
    row.rate = row.last = 60;
    row.mask.weights = {0, 1};
    row.grip.joint = row.contact.joint = 1;
    row.tip = anim::ActionTip{{0, 0, 0.1f}, 0};
    anim::ActionPivot slide;
    slide.translate = true;
    slide.axis = {0, 0, 1};
    slide.keys = {{0, 0.9f}, {60, 0.9f}};
    row.pivots.push_back(slide);
    anim::AnimationClip candidate = *original;
    anim::ClipTrack translation;
    translation.jointNameHash = 2;
    translation.componentCount = 3;
    translation.interpolation = anim::AnimInterpolation::Linear;
    translation.times = {0};
    translation.values = {0.0004f, 0, 0};
    candidate.tracks.push_back(translation);
    anim::ClipTrack rotation;
    rotation.jointNameHash = 2;
    rotation.targetType = anim::AnimTargetType::Rotation;
    rotation.componentCount = 4;
    rotation.interpolation = anim::AnimInterpolation::Linear;
    rotation.times = {0};
    rotation.values = {0, 0.0007f, 0, 0.99999976f};
    candidate.tracks.push_back(rotation);
    auto counter = rotation;
    counter.jointNameHash = 1;
    counter.values[1] = -counter.values[1];
    candidate.tracks.push_back(counter);

    const auto bind = anim::MakeBindPose(skeleton);
    auto sample = anim::SamplePose(skeleton, candidate, 0);
    anim::Pose layered;
    ASSERT_TRUE(anim::ApplyActionLayer(row, bind, sample, layered));
    std::array<float, 16> frame{};
    ASSERT_TRUE(anim::ComputeJointMatrix(skeleton, layered, row.grip.joint, frame.data()));
    const auto world = [&](float scale, float reach) {
        return glm::vec3(scale * frame[12] + reach * frame[8],
                         scale * frame[13] + reach * frame[9],
                         scale * frame[14] + reach * frame[10]);
    };
    EXPECT_NEAR(glm::length(world(2, 0)), 0.0008f, 1e-7f);
    EXPECT_NEAR(glm::distance(world(2, 1), glm::vec3(0, 0, 1)), 0.0022f, 1e-7f);
    EXPECT_TRUE(ActionAccuracy(skeleton, row, candidate, 1));
    EXPECT_FALSE(ActionAccuracy(skeleton, row, candidate, 2));
    row.pivots[0].keys.clear();
    EXPECT_TRUE(ActionAccuracy(skeleton, row, candidate, 2));
    EXPECT_FALSE(ActionAccuracy(skeleton, row, candidate, 3)) << "hand alone exceeds one mm";
    EXPECT_FALSE(ActionAccuracy(skeleton, row, candidate)) << "maximum pack scale";
    anim::AnimationClip gait = *original;
    auto parent = translation;
    parent.jointNameHash = 1;
    parent.targetType = anim::AnimTargetType::Scale;
    parent.values = {2, 2, 2};
    gait.tracks.push_back(parent);
    EXPECT_FALSE(ActionAccuracy(skeleton, row, candidate, 2, {&gait, 1}));

    // Independent gait cycles: compression error occurs ONLY at action time 0.0 while
    // movement scaling spikes to 2x at gait cycle 0.5 (where fmod(0, 1) == 0 has scale 1x).
    anim::AnimationClip pulsedCandidate = *original;
    auto pulsedTrans = translation;
    pulsedTrans.times = {0.0f, 0.2f, 1.0f};
    pulsedTrans.values = {0.0004f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    pulsedCandidate.tracks.push_back(pulsedTrans);
    auto pulsedRot = rotation;
    pulsedRot.times = {0.0f, 0.2f, 1.0f};
    pulsedRot.values = {0, 0.0007f, 0, 0.99999976f, 0, 0, 0, 1, 0, 0, 0, 1};
    pulsedCandidate.tracks.push_back(pulsedRot);
    auto pulsedCounter = pulsedRot;
    pulsedCounter.jointNameHash = 1;
    pulsedCounter.values[1] = -0.0007f;
    pulsedCandidate.tracks.push_back(pulsedCounter);
    anim::AnimationClip outOfPhaseGait = *original;
    auto phasedScale = parent;
    phasedScale.times = {0.0f, 0.5f, 1.0f};
    phasedScale.values = {1, 1, 1, 2, 2, 2, 1, 1, 1};
    outOfPhaseGait.tracks.push_back(phasedScale);
    EXPECT_TRUE(ActionAccuracy(skeleton, row, pulsedCandidate, 2));
    EXPECT_FALSE(ActionAccuracy(skeleton, row, pulsedCandidate, 2, {&outOfPhaseGait, 1}));

    // Tighter candidate still passes across all independent gait phases.
    pulsedCandidate.tracks[0].values[0] = 0.0001f;
    EXPECT_TRUE(ActionAccuracy(skeleton, row, pulsedCandidate, 2, {&outOfPhaseGait, 1}));

    // At the largest scale the grip moves opposite to the blade. Smaller figures
    // lose that cancellation, even though every joint remains inside tolerance.
    row.pivots[0] = slide;
    candidate.tracks[0].values[0] = 0.00008f;
    candidate.tracks[1].values = {0, -0.0012f, 0, 0.99999928f};
    candidate.tracks[2].values = {0, 0.0012f, 0, 0.99999928f};
    sample = anim::SamplePose(skeleton, candidate, 0);
    ASSERT_TRUE(anim::ApplyActionLayer(row, bind, sample, layered));
    ASSERT_TRUE(anim::ComputeJointMatrix(skeleton, layered, row.grip.joint, frame.data()));
    EXPECT_LT(glm::distance(world(10, 1), glm::vec3(0, 0, 1)), 0.002f);
    EXPECT_GT(glm::distance(world(0.1f, 1), glm::vec3(0, 0, 1)), 0.002f);
    EXPECT_FALSE(ActionAccuracy(skeleton, row, candidate));
}

TEST_F(CharacterActions, TenBodiesIncludeOwnerFrameAndPalettesInThePictureBudget) {
    ASSERT_NO_FATAL_FAILURE(Install());
    // Reload with dense multi-pivot curves (16 pivots x 481 keys = 7,696 keys) so
    // the 10-body blend at frame 120 exercises O(1) cached pivot bounds rather than key scans.
    {
        auto document = Json::parse(Bytes(actions));
        document["schema"] = "luminumbra.actions.v2";
        Json denseKeys = Json::array();
        for (int k = 0; k <= 480; ++k) {
            denseKeys.push_back(Json::array({k, 10.0 + 10.0 * static_cast<double>(k) / 480.0}));
        }
        Json denseSlideKeys = Json::array();
        for (int k = 0; k <= 480; ++k) {
            denseSlideKeys.push_back(
                Json::array({k, 0.01 + 0.01 * static_cast<double>(k) / 480.0}));
        }
        Json densePivots = Json::array();
        for (int p = 0; p < 16; ++p) {
            const bool slide = (p % 2) == 1;
            densePivots.push_back({{"id", "p_" + std::to_string(p)},
                                   {"parent", nullptr},
                                   {"axis", {0, 0, 1}},
                                   {"point_m", {0, 0.1, 0}},
                                   {"motion", slide ? "translate" : "rotate"},
                                   {"keys", slide ? denseSlideKeys : denseKeys}});
        }
        for (auto& row : document["entries"]) {
            row["rate"] = 480;
            row["first"] = 0;
            row["last"] = 480;
            row["markers"] = {{{"frame", 48}, {"kind", "sound"}},
                              {{"frame", 240}, {"kind", "hit"}},
                              {{"frame", 240}, {"kind", "flame"}},
                              {{"frame", 408}, {"kind", "link"}}};
            row["camera"] = {{0, 0, 0, 0}, {240, 1, 0, 0}, {480, 0, 0, 0}};
            row["pivots"] = densePivots;
            row["tip"] = {{"point_m", {0, 0, 0.5}}, {"pivot", nullptr}};
        }
        Write(actions, document);
        auto pack = Json::parse(Bytes(dir / kCharacterPackFile));
        pack["roles"]["player"]["actions"]["sha256"] = body::Sha256Hex(Bytes(actions));
        Write(dir / kCharacterPackFile, pack);
        std::vector<std::string> errors;
        ASSERT_TRUE(models.ReloadPack(dir, errors)) << (errors.empty() ? "" : errors.front());
        figure = models.Find("fixture", CharacterRole::Player);
        ASSERT_NE(figure, nullptr);
    }
    static_assert(App::kActionBodyBudget == 10);
    const auto clockProbe = ThreadNowMicros();
#if defined(__linux__) || defined(__APPLE__) || (defined(_WIN32) && !defined(__CYGWIN__))
    EXPECT_TRUE(clockProbe.perThreadCpu);
#endif
    const auto measure = [&](bool armed) {
        OwnBody owner;
        auto host = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
        // Keep host->palette smaller than the visual rig to verify Dress() does not copy it.
        host->palette.resize(16);
        std::vector<float> submitted(figure->skeleton().joints.size() * 16);
        Player local;
        if (!armed) {
            local.motion.action = nullptr;
        }
        auto frame = owner.Dress(figure, host, local.motion, 0);
        std::array<Player, App::kActionBodyBudget - 1> players{};
        std::array<std::vector<float>, App::kActionBodyBudget - 1> palettes;
        for (auto& palette : palettes) {
            palette.resize(submitted.size());
        }
        for (auto& player : players) {
            if (!armed) {
                player.motion.action = nullptr;
            }
            figure->Prepare(player.play, player.pose);
            player.Step(*figure, 0, 0);
        }
        constexpr int frames = 240;
        std::array<double, frames> micros{};
        std::size_t events = 0;
        std::size_t allocations = 0;
        std::size_t ownerAllocations = 0;
        {
            Luminumbra::TestSupport::AllocationScope counter;
            for (int i = 0; i < frames; ++i) {
                const double begin = ThreadNowMicros().micros;
                const auto start = counter.calls();
                local.motion.speed = (i % 60 < 30) ? 1.25f : 6.0f;
                local.input.current.sequence = i < 120 ? 1 : 2;
                local.input.progress = static_cast<float>(i % 120) / 120;
                frame = owner.Dress(figure, host, local.motion, 1.0f / 120);
                submitted = frame->palette;
                events += owner.Action()->count;
                ownerAllocations += counter.calls() - start;
                for (std::size_t j = 0; j < players.size(); ++j) {
                    auto& player = players[j];
                    player.motion.speed = local.motion.speed;
                    player.input.current.sequence = local.input.current.sequence;
                    player.Step(*figure, local.input.progress, 1.0f / 120);
                    anim::ComputeJointPalette(figure->skeleton(), player.pose, palettes[j]);
                    events += player.play.Action()->count;
                }
                micros[static_cast<std::size_t>(i)] = ThreadNowMicros().micros - begin;
            }
            allocations = counter.calls();
        }
        EXPECT_EQ(events, armed ? App::kActionBodyBudget * 8 : 0u);
        EXPECT_EQ(submitted, palettes.front());
        EXPECT_EQ(allocations, ownerAllocations);
        // One immutable shared view and one palette. Debug iterators may have a proxy.
        EXPECT_LE(ownerAllocations, 3u * frames);
#ifdef NDEBUG
        EXPECT_LE(ownerAllocations, 2u * frames);
#endif
        std::ranges::sort(micros);
        return micros[frames * 99 / 100];
    };
    const double baseline = measure(false);
    const double equipped = measure(true);
    RecordProperty("ten_body_clock_mode", clockProbe.perThreadCpu ? "thread_cpu" : "wall_fallback");
    RecordProperty("ten_body_unarmed_p99_us", std::to_string(baseline));
    RecordProperty("ten_body_equipped_p99_us", std::to_string(equipped));
    RecordProperty("ten_body_p99_delta_us", std::to_string(equipped - baseline));
    const bool enforceTiming =
        clockProbe.perThreadCpu ||
        Luminumbra::Core::ReadEnvironment("LUMINUMBRA_PERF_WORKER").has_value();
    if (enforceTiming) {
        EXPECT_LT(equipped, 8200.0);
#ifdef NDEBUG
        EXPECT_LE(equipped - baseline, 140.0);
        EXPECT_LE(equipped, 350.0);
#endif
    }
}

} // namespace
