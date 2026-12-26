#include "../../tools/ActionCompression.h"
#include "../support/AllocationScope.h"
#include "../support/UniqueTempPath.h"
#include "app/BodyKit.h"
#include "game/CharacterModels.h"
#include "game/OwnBody.h"
#include "luminumbra_common/core/BoundedFile.h"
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
#include <utility>
#include <vector>

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace Luminumbra::BodyKitFixture {
void WriteActionSources(const std::filesystem::path& dir, bool helper);
}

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
        models = CharacterModels{};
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
    models = CharacterModels{};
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
    const auto* original = figure;
    models.AssignTextureSets(7);
    const auto packFile = dir / kCharacterPackFile;
    auto pack = Json::parse(Bytes(packFile));
    pack["action_style"] = "animated";
    pack["roles"]["visitor"] = pack.at("roles").at("player");
    Write(packFile, pack);
    std::atomic<bool> valid{true};
    std::atomic<unsigned> pictures{0};
    std::atomic<bool> sawReplacement{false};
    std::jthread reader([&](std::stop_token stop) {
        Player player;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
            auto snapshot = models.Acquire("fixture", CharacterRole::Visitor);
            if (!snapshot || !snapshot->Actions() || snapshot->textureSet() != 7 ||
                !models.Find("fixture", CharacterRole::Player)) {
                valid = false;
                break;
            }
            player.Step(*snapshot, 0.4f, 0.01f);
            if (!player.play.Action() || !player.play.Action()->clip ||
                player.play.actions->generation.get() != snapshot->Actions()) {
                valid = false;
                break;
            }
            if (snapshot.get() != original) {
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
    EXPECT_NE(current.get(), original);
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
}

TEST_F(CharacterActions, NamedSimultaneousContactsAndTranslatingParts) {
    ASSERT_NO_FATAL_FAILURE(Install());
    auto document = Json::parse(Bytes(actions));
    document["schema"] = "luminumbra.actions.v2";
    for (auto& row : document["entries"]) {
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
    figure = models.Find("fixture", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    Player player;
    player.Step(*figure, 0, 0);
    player.Step(*figure, 0.2f, 0.1f);
    player.Step(*figure, 0.51f, 0.1f);
    const auto& frame = *player.play.Action();
    ASSERT_EQ(frame.count, 2u);
    EXPECT_EQ(frame.events[0].marker.name, "edge");
    EXPECT_EQ(frame.events[1].marker.name, "haft");
    EXPECT_FLOAT_EQ(frame.pivotDegrees[0], 10);
    EXPECT_FLOAT_EQ(frame.pivotMetres[3], 0.01f);
    ASSERT_TRUE(frame.clip->tip.has_value());
    EXPECT_EQ(frame.clip->tip->pivot, 3);
    player.input.stop = App::ActionStop::Cancel;
    player.Step(*figure, 0.51f, 0);
    EXPECT_FLOAT_EQ(frame.pivotMetres[3], 0.01f);
    player.Step(*figure, 0.51f, 0.1f);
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
            if (active.play.actions->duration == 0) {
                EXPECT_NEAR(active.pose.joints[hand].translation[0] -
                                base.pose.joints[hand].translation[0],
                            0.01f,
                            1e-6f);
            }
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
    const auto* other = visitors.FigureFor({body::BodyKind::Avatar, 2, 1});
    ASSERT_EQ(other, figure);
    Player visitor;
    visitor.Step(*other, 0, 0);
    visitor.Step(*other, 0.1f, 0.1f);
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
    EXPECT_EQ(own.Action()->count, 0u);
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
        ASSERT_NE(player.play.cursor.queued, nullptr);
        player.input.stop = reason;
        player.input.inHand = true;
        player.Step(*figure, 0.4f, 0.01f);
        EXPECT_EQ(linked.clip, nullptr);
        EXPECT_EQ(player.play.cursor.queued, nullptr);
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
            ASSERT_NE(frame.curveClip, nullptr);
            EXPECT_NEAR(frame.pivotDegrees[0], 8, 1e-5f);
            EXPECT_NEAR(frame.camera[0], 0.8f, 1e-5f);
            constexpr float step = 0.0001f;
            player.Step(*figure, 0.4f + step, step);
            EXPECT_LT(glm::distance((point(1) - tip) / step, speed), 0.3f);
            EXPECT_NEAR((frame.pivotDegrees[0] - 8) / step, 20, 0.5f);
            EXPECT_NEAR((frame.camera[0] - 0.8f) / step, 2, 0.05f);
            player.Step(*figure, 0.49f, 0.09f);
            EXPECT_EQ(player.play.actions->duration, 0);
            EXPECT_NEAR(frame.pivotDegrees[0], cancel ? 0 : 9.8f, 1e-5f);
            EXPECT_NEAR(frame.camera[0], cancel ? 0 : 0.98f, 1e-5f);
            EXPECT_GT(glm::distance(point(1), tip), 0.1f);
        }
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
    constexpr float dt = 0.0001f;
    for (const float cut : {0.08f, 0.35f, 0.5f, 0.75f, 0.99f}) {
        Player player;
        player.Step(*figure, cut - dt, 0);
        ASSERT_NE(player.play.Action(), nullptr);
        ASSERT_NE(player.play.Action()->clip, nullptr);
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
            player.Step(*figure, dt, dt);
            EXPECT_NEAR(delta(at) / dt, speed, 0.2f);
            player.Step(*figure, 0.02f, 0.02f - dt);
            before = angle();
            player.Step(*figure, 0.02f + dt, dt);
        }
        player.Step(*figure, 0.5f, 0.1f);
        EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
        EXPECT_EQ(player.play.actions->duration, 0);
    }
}

TEST_F(CharacterActions, CarryDoesNotReverseWhenTheTargetPassesAHalfTurn) {
    ASSERT_NO_FATAL_FAILURE(Install());
    Player player;
    player.Step(*figure, 0.98f, 0);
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
    static_assert(App::kActionBodyBudget == 10);
    const auto measure = [&](bool armed) {
        OwnBody owner;
        auto host = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
        host->palette.resize(figure->skeleton().joints.size() * 16);
        std::vector<float> submitted = host->palette;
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
        using Clock = std::chrono::steady_clock;
        {
            Luminumbra::TestSupport::AllocationScope counter;
            for (int i = 0; i < frames; ++i) {
                const auto begin = Clock::now();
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
                micros[static_cast<std::size_t>(i)] =
                    std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
            }
            allocations = counter.calls();
        }
        EXPECT_EQ(events, armed ? App::kActionBodyBudget * 8 : 0u);
        EXPECT_EQ(submitted, palettes.front());
        EXPECT_EQ(allocations, ownerAllocations);
        // One immutable shared view and one palette. Debug iterators may have a proxy.
        EXPECT_LE(ownerAllocations, 3u * frames);
        std::ranges::sort(micros);
        return micros[frames * 99 / 100];
    };
    const double baseline = measure(false);
    const double equipped = measure(true);
    RecordProperty("ten_body_unarmed_p99_us", std::to_string(baseline));
    RecordProperty("ten_body_equipped_p99_us", std::to_string(equipped));
    RecordProperty("ten_body_p99_delta_us", std::to_string(equipped - baseline));
    EXPECT_LT(equipped, 8200.0);
#ifdef NDEBUG
    EXPECT_LE(equipped - baseline, 140.0);
    EXPECT_LE(equipped, 350.0);
#endif
}

} // namespace
