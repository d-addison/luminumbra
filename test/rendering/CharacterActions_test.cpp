#include "../../tools/ActionCompression.h"
#include "../support/AllocationScope.h"
#include "../support/UniqueTempPath.h"
#include "app/BodyKit.h"
#include "game/CharacterModels.h"
#include "game/OwnBody.h"
#include "player/BodyView.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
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
    const auto* other = visitors.FigureFor({body::BodyKind::Avatar, 2, 1});
    ASSERT_EQ(other, figure);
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
    EXPECT_EQ(visitor.play.Action()->count, 3u);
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
    player.Step(*figure, 0.6f, 0);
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
    EXPECT_EQ(linked.clip->name, "return");
    ASSERT_EQ(linked.count, 4u);
    EXPECT_EQ(linked.events[0].sequence, 1u);
    EXPECT_EQ(linked.events[0].marker.kind, anim::ActionEvent::Hit);
    EXPECT_EQ(linked.events[3].sequence, 2u);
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
        ASSERT_NE(player.play.actions->queued, nullptr);
        player.input.stop = reason;
        player.input.inHand = true;
        player.Step(*figure, 0.4f, 0.01f);
        EXPECT_EQ(linked.clip, nullptr);
        EXPECT_EQ(player.play.actions->queued, nullptr);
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
    player.Step(*figure, 0.5f, 0);
    ASSERT_NE(player.play.Action(), nullptr);
    const auto& result = *player.play.Action();
    ASSERT_NE(result.clip, nullptr);
    EXPECT_LT(result.frame, 30);
    EXPECT_EQ(result.count, 1u);
    player.Step(*figure, 0.7f, 0.2f);
    EXPECT_FLOAT_EQ(result.frame, 30);
    ASSERT_EQ(result.count, 2u);
    EXPECT_EQ(result.events[0].marker.kind, anim::ActionEvent::Hit);
    const auto hand = result.clip->grip.joint;
    EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
    player.Step(*figure, 0.65f, 0.01f);
    player.Step(*figure, 0.7f, 0.002f);
    EXPECT_EQ(result.count, 0u);
    EXPECT_NEAR(player.pose.joints[hand].rotation[1], 0.5f, 1e-5f);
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
            const float* r = player.pose.joints[hand].rotation;
            return 2.0f * std::atan2(r[1], r[3]);
        };
        float before = angle();
        player.Step(*figure, cut, dt);
        for (int i = 0; i < 2; ++i) {
            const float at = angle();
            const float speed = (at - before) / dt;
            EXPECT_GT(std::abs(speed), 0.1f);
            player.input.current = {
                "tool", i == 0 ? "recover" : "chop", static_cast<std::uint64_t>(2 + i)};
            player.Step(*figure, 0, 0);
            EXPECT_FLOAT_EQ(angle(), at);
            player.Step(*figure, dt, dt);
            EXPECT_NEAR((angle() - at) / dt, speed, 0.2f);
            player.Step(*figure, 0.02f, 0.02f - dt);
            before = angle();
            player.Step(*figure, 0.02f + dt, dt);
        }
        player.Step(*figure, 0.5f, 0.1f);
        EXPECT_NEAR(angle(), 1.04719755f, 1e-5f);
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
    const auto x = [&] {
        return player.pose.joints[hand].translation[0];
    };
    const float rest = x();
    response.joints[hand].translation[0] += 0.002f;
    player.Step(*figure, 0.21f, 0.01f);
    const float at = x();
    EXPECT_NEAR(at - rest, 0.002f, 1e-6f);
    player.input.stop = App::ActionStop::Stun;
    player.Step(*figure, 0.21f, 0);
    EXPECT_FLOAT_EQ(x(), at);
    player.Step(*figure, 0.21f, 0.0001f);
    EXPECT_NEAR((x() - at) / 0.0001f, 0.2f, 0.002f);
    player.Step(*figure, 0.21f, 0.1f);
    EXPECT_FLOAT_EQ(x(), rest);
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
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded));
    auto& track = decoded.tracks.front();
    track.values[3] = 0.00051f;
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded));
    track.times[1] = 0.65f;
    track.values[3] = 0.00099f;
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded));
    track.values[3] = 0.00101f;
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded));
    track.times = {0, 1.0f / 60};
    track.interpolation = anim::AnimInterpolation::CubicSpline;
    track.values = {0, 0, 0, 0, 0, 0.3f, 0.3f, 0, 0, -0.3f, 0, 0, 0, 0, 0.3f, 0, 0, 0};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded)) << "only the middle of the arc drifts";
    track.targetType = anim::AnimTargetType::Rotation;
    track.componentCount = 4;
    track.interpolation = anim::AnimInterpolation::Linear;
    track.values = {0, 0, 0, 1, 0, 0.0023f, 0, 0.9999974f};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded)) << "rotation exceeds a quarter degree";
    track.jointNameHash = 1;
    track.times = {0, 1};
    // A small rotation can move the socket too far while the finger is still in bounds.
    track.values = {0, 0, 0, 1, 0, 0.0015f, 0, 0.99999887f};
    EXPECT_FALSE(ActionAccuracy(skeleton, row, decoded));
    row.grip.offset = {};
    EXPECT_TRUE(ActionAccuracy(skeleton, row, decoded));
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

TEST_F(CharacterActions, TenPreparedPlayersAllocateNothingAndReportCpuTime) {
    ASSERT_NO_FATAL_FAILURE(Install());
    static_assert(App::kActionBodyBudget == 10);
    const auto measure = [&](bool armed) {
        std::array<Player, App::kActionBodyBudget> players{};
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
        using Clock = std::chrono::steady_clock;
        {
            Luminumbra::TestSupport::AllocationScope counter;
            for (int i = 0; i < frames; ++i) {
                const auto begin = Clock::now();
                for (auto& player : players) {
                    player.motion.speed = (i % 60 < 30) ? 1.25f : 6.0f;
                    player.input.current.sequence = i < 120 ? 1 : 2;
                    player.Step(*figure, static_cast<float>(i % 120) / 120, 1.0f / 120);
                    events += player.play.Action()->count;
                }
                micros[static_cast<std::size_t>(i)] =
                    std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
            }
            allocations = counter.calls();
        }
        EXPECT_EQ(events, armed ? players.size() * 8 : 0u);
        EXPECT_EQ(allocations, 0u);
        std::ranges::sort(micros);
        return micros[frames * 99 / 100];
    };
    const double baseline = measure(false);
    const double equipped = measure(true);
    RecordProperty("ten_body_unarmed_p99_us", std::to_string(baseline));
    RecordProperty("ten_body_equipped_p99_us", std::to_string(equipped));
    RecordProperty("ten_body_p99_delta_us", std::to_string(equipped - baseline));
}

} // namespace
