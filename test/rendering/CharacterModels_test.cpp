// A character model installed as a local pack: which clip each way of moving picks, what a
// pack file may say, and a real compiled kit admitted as a figure.

#include "../support/UniqueTempPath.h"
#include "../support/OptionalValue.h"
#include "game/CharacterModels.h"
#include "game/CharacterMotion.h"
#include "game/CharacterPack.h"
#include "game/OwnBody.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "player/BodyView.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>
#include <string>
#include <system_error>
#include <vector>

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace Luminumbra::BodyKitFixture {
void WriteBipedSources(const std::filesystem::path& dir, const std::vector<std::string>& clips);
} // namespace Luminumbra::BodyKitFixture

namespace {

namespace fs = std::filesystem;
using namespace Luminumbra::Client;

class TempDir {
public:
    TempDir()
        : path_(Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_character_")) {}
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

void Write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

constexpr float kWalk = 3.6f;

MoveInput Input(float speed) {
    MoveInput input;
    input.speed = speed;
    return input;
}

TEST(CharacterMotion, SpeedAndStancePickTheClip) {
    const MoveSpeeds speeds;
    EXPECT_EQ(ChooseMove(Input(0.0f), speeds), Move::Idle);
    EXPECT_EQ(ChooseMove(Input(kWalk), speeds), Move::Walk);
    EXPECT_EQ(ChooseMove(Input(speeds.run), speeds), Move::Run);
    auto crouched = Input(0.0f);
    crouched.crouched = true;
    EXPECT_EQ(ChooseMove(crouched, speeds), Move::Crouch);
    crouched.speed = 1.5f;
    EXPECT_EQ(ChooseMove(crouched, speeds), Move::CrouchWalk);
    auto lying = Input(0.5f);
    lying.lying = true;
    EXPECT_EQ(ChooseMove(lying, speeds), Move::Crawl);
    auto holding = Input(0.0f);
    holding.holding = true;
    EXPECT_EQ(ChooseMove(holding, speeds), Move::Grip);
    auto wall = Input(0.0f);
    wall.wall_ahead = true;
    EXPECT_EQ(ChooseMove(wall, speeds), Move::WallPull);
    wall.speed = speeds.run;
    EXPECT_EQ(ChooseMove(wall, speeds), Move::Run) << "a wall does not stop a runner's stride";
}

TEST(CharacterMotion, AMissingClipFallsBackToTheNearestOne) {
    const auto only = [](std::initializer_list<Move> moves) {
        return [moves](Move move) {
            for (const Move m : moves)
                if (m == move)
                    return true;
            return false;
        };
    };
    EXPECT_EQ(ResolveMove(Move::Crawl, only({Move::Idle, Move::Walk, Move::CrouchWalk})),
              Move::CrouchWalk);
    EXPECT_EQ(ResolveMove(Move::Crawl, only({Move::Idle, Move::Walk})), Move::Walk);
    EXPECT_EQ(ResolveMove(Move::Run, only({Move::Idle, Move::Walk})), Move::Walk);
    EXPECT_EQ(ResolveMove(Move::WallPull, only({Move::Idle, Move::Grip})), Move::Grip);
    EXPECT_EQ(ResolveMove(Move::Crouch, only({Move::Idle})), Move::Idle);
    EXPECT_FALSE(ResolveMove(Move::Walk, only({Move::Run})).has_value());
}

TEST(CharacterMotion, LocomotionFollowsGroundSpeedAndStaysInRange) {
    const MoveSpeeds speeds;
    EXPECT_FLOAT_EQ(ClipRate(Move::Walk, speeds.walk, speeds), 1.0f);
    EXPECT_FLOAT_EQ(ClipRate(Move::Idle, 3.0f, speeds), 1.0f);
    EXPECT_LE(ClipRate(Move::Run, 100.0f, speeds), 2.0f);
    EXPECT_GE(ClipRate(Move::Walk, 0.01f, speeds), 0.4f);
    EXPECT_FLOAT_EQ(ClipRate(Move::Crawl, 0.0f, speeds), 0.0f);
}

constexpr const char* kGoodPack =
    R"({"schema":"luminumbra.character_pack.v1","race":"dipsnout","scale":1.0,
        "roles":{"player":{"kit":"a/rig.body_rig.manifest.json","albedo":"a/c.ltex"}}})";

TEST(CharacterPack, ParsesAndResolvesMissingRolesToTheNextOne) {
    CharacterPack pack;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseCharacterPack(kGoodPack, pack, errors)) << errors.size();
    EXPECT_EQ(pack.race, "dipsnout");
    ASSERT_NE(pack.Resolve(CharacterRole::Visitor), nullptr);
    EXPECT_EQ(pack.Resolve(CharacterRole::Visitor)->kit, "a/rig.body_rig.manifest.json");
    EXPECT_EQ(pack.Resolve(CharacterRole::Villager)->albedo, "a/c.ltex");
}

TEST(CharacterPack, ReadsTheThreeTextures) {
    CharacterPack pack;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseCharacterPack(
        R"({"schema":"luminumbra.character_pack.v1","race":"x","roles":{"player":{"kit":"k",
            "albedo":"a.ktx2","normal":"n.ktx2","orm":"o.ktx2"}}})",
        pack,
        errors));
    EXPECT_EQ(pack.Entry(CharacterRole::Player).normal, "n.ktx2");
    EXPECT_EQ(pack.Entry(CharacterRole::Player).orm, "o.ktx2");
    EXPECT_FALSE(ParseCharacterPack(
        R"({"schema":"luminumbra.character_pack.v1","race":"x","roles":{"player":{"kit":"k",
            "orm":"o.ktx2"}}})",
        pack,
        errors))
        << "a surface map without a colour map";
}

TEST(CharacterPack, RefusesWhatItCannotUse) {
    const auto refused = [](const std::string& text) {
        CharacterPack pack;
        std::vector<std::string> errors;
        return !ParseCharacterPack(text, pack, errors) && !errors.empty();
    };
    const auto with_kit = [](const std::string& kit) {
        return R"({"schema":"luminumbra.character_pack.v1","race":"x","roles":{"player":{"kit":")" +
               kit + R"("}}})";
    };
    EXPECT_TRUE(refused("not json"));
    EXPECT_TRUE(refused(R"({"race":"x","roles":{"player":{"kit":"k"}}})")) << "no schema";
    EXPECT_TRUE(refused(with_kit("../escape.json")));
    EXPECT_TRUE(refused(with_kit("/abs/kit.json")));
    EXPECT_TRUE(refused(with_kit("a\\\\b.json")));
    EXPECT_TRUE(refused(with_kit("c:kit.json")));
    EXPECT_TRUE(refused(R"({"schema":"luminumbra.character_pack.v1","race":"x","extra":1,
                            "roles":{"player":{"kit":"k"}}})"));
    EXPECT_TRUE(refused(R"({"schema":"luminumbra.character_pack.v1","race":"x",
                            "roles":{"king":{"kit":"k"}}})"));
    EXPECT_TRUE(refused(R"({"schema":"luminumbra.character_pack.v1","race":"x",
                            "roles":{"player":{"albedo":"a.ltex"}}})"));
    EXPECT_TRUE(refused(R"({"schema":"luminumbra.character_pack.v1","race":"X Y",
                            "roles":{"player":{"kit":"k"}}})"));
    EXPECT_TRUE(refused(R"({"schema":"luminumbra.character_pack.v1","race":"x","scale":50,
                            "roles":{"player":{"kit":"k"}}})"));
}

// A head of tens of thousands of indices is read as written: the range is the model's, never
// a number of the game's.
TEST(CharacterPack, ALargeHeadRangeIsReadFromTheFileAsItIs) {
    CharacterPack pack;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseCharacterPack(
        R"({"schema":"luminumbra.character_pack.v1","race":"x","roles":{"player":{"kit":"k",
            "head_hidden":[{"first":6000,"count":37812},{"first":3000,"count":18000},
                           {"first":900,"count":9000},{"first":300,"count":3600}]}}})",
        pack,
        errors));
    const auto& player = pack.Entry(CharacterRole::Player);
    ASSERT_EQ(player.head_hidden.size(), 4u);
    EXPECT_EQ(player.head_hidden[0], (IndexRange{6000, 37812}));
    EXPECT_EQ(player.head_hidden[3], (IndexRange{300, 3600}));
}

TEST(CharacterPack, TheHeadRangeIsOneForEachDetailLevelInWholeTriangles) {
    const auto with = [](const std::string& fields) {
        return R"({"schema":"luminumbra.character_pack.v1","race":"x","roles":{"player":{"kit":"k",)" +
               fields + "}}}";
    };
    CharacterPack pack;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseCharacterPack(
        with(
            R"("head_hidden":[{"first":300,"count":600},{"first":90,"count":30}],"hand":"grip_l")"),
        pack,
        errors));
    const auto& player = pack.Entry(CharacterRole::Player);
    ASSERT_EQ(player.head_hidden.size(), 2u);
    EXPECT_EQ(player.head_hidden[0], (IndexRange{300, 600}));
    EXPECT_EQ(player.head_hidden[1], (IndexRange{90, 30}));
    EXPECT_EQ(player.hand, "grip_l");
    const auto refused = [&](const std::string& fields) {
        CharacterPack bad;
        std::vector<std::string> why;
        return !ParseCharacterPack(with(fields), bad, why) && !why.empty();
    };
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":1,"count":3}])")) << "not a whole triangle";
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":0,"count":4}])"));
    EXPECT_TRUE(refused(R"("head_hidden":[])"));
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":0}])"));
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":0,"count":3,"x":1}])"));
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":-3,"count":3}])"));
    EXPECT_TRUE(refused(R"("head_hidden":[{"first":4294967295,"count":3}])"));
    EXPECT_TRUE(refused(R"("head_hidden":3)"));
    EXPECT_TRUE(refused(R"("hand":"../x")"));
    EXPECT_TRUE(refused(R"("hand":7)"));
    std::string many = R"("head_hidden":[)";
    for (std::size_t level = 0; level <= kMaxDetailLevels; ++level)
        many += std::string(level ? "," : "") + R"({"first":0,"count":3})";
    EXPECT_TRUE(refused(many + "]")) << "more levels than a mesh has";
}

TEST(CharacterModelsTest, NothingInstalledMeansNoFigureAndNoError) {
    const TempDir temp;
    CharacterModels models;
    std::vector<std::string> errors;
    EXPECT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 0u);
    EXPECT_TRUE(errors.empty());
    EXPECT_TRUE(models.empty());
    VisitorFigures visitors;
    visitors.Use(&models, "");
    EXPECT_EQ(visitors.FigureFor({luminumbra::body::BodyKind::Avatar, 7, 1}), nullptr);
}

TEST(CharacterModelsTest, ABrokenPackIsReportedAndSkipped) {
    const TempDir temp;
    Write(temp.path() / kCharacterPacksDirectory / "bad" / kCharacterPackFile, "{}");
    Write(temp.path() / kCharacterPacksDirectory / "gone" / kCharacterPackFile, kGoodPack);
    CharacterModels models;
    std::vector<std::string> errors;
    EXPECT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 0u);
    bool bad = false;
    bool gone = false;
    for (const auto& error : errors) {
        bad = bad || error.find("pack bad") != std::string::npos;
        gone = gone || error.find("pack gone") != std::string::npos;
    }
    EXPECT_TRUE(bad) << "a pack that is not a pack says so";
    EXPECT_TRUE(gone) << "a pack whose kit is missing says so";
    EXPECT_TRUE(models.empty());
}

// A compiled biped installed as the pack "tester" below `root`. `fields` are more fields of its
// player role.
void InstallTester(const fs::path& root, const std::string& fields = {}) {
    const auto pack = root / kCharacterPacksDirectory / "tester";
    fs::create_directories(pack);
    Luminumbra::BodyKitFixture::WriteBipedSources(pack, {"idle", "walk", "run"});
    testing::internal::CaptureStderr();
    EXPECT_TRUE(process_gltf_checked((pack / "rig.gltf").string(), (pack / "rig.lmesh").string()));
    (void)testing::internal::GetCapturedStderr();
    fs::remove(pack / "rig.gltf");
    fs::remove(pack / "rig.body_rig_source.json");
    Write(pack / kCharacterPackFile,
          R"({"schema":"luminumbra.character_pack.v1","race":"tester",
              "roles":{"player":{"kit":"rig.body_rig.manifest.json")" +
              fields + "}}}");
}

TEST(CharacterModelsTest, AnInstalledKitBecomesAFigureThatPicksItsClips) {
    const TempDir temp;
    InstallTester(temp.path());

    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    EXPECT_EQ(models.FirstRace(), "tester");
    const auto* figure = models.Find("tester", CharacterRole::Visitor);
    ASSERT_NE(figure, nullptr) << "a pack with one role serves the others";
    EXPECT_EQ(models.Find("nobody", CharacterRole::Player), nullptr);
    EXPECT_TRUE(figure->Has(Move::Idle));
    EXPECT_TRUE(figure->Has(Move::Run));
    EXPECT_FALSE(figure->Has(Move::Crawl));
    EXPECT_FALSE(figure->mesh().empty());

    App::FigurePlay play;
    luminumbra::animation::Pose pose;
    App::FigureMotion motion;
    figure->Pose(motion, 0.1f, play, pose);
    EXPECT_FALSE(pose.joints.empty());
    EXPECT_GE(play.clip, 0);
    const int idle = play.clip;
    motion.speed = 6.0f;
    figure->Pose(motion, 0.1f, play, pose);
    EXPECT_NE(play.clip, idle) << "running picks the run clip";
    EXPECT_EQ(play.from, idle) << "and blends from the one it left";
    motion.lying = true;
    figure->Pose(motion, 0.1f, play, pose);
    EXPECT_GE(play.clip, 0) << "a missing crawl clip still shows something";

    VisitorFigures visitors;
    visitors.Use(&models, "");
    const luminumbra::body::BodyKey key{luminumbra::body::BodyKind::Avatar, 3, 1};
    EXPECT_EQ(visitors.FigureFor(key), figure) << "the first installed race is the default";
    visitors.SetRace(key, "nobody");
    EXPECT_EQ(visitors.FigureFor(key), nullptr) << "an uninstalled race stays a box";
}

// The compiled Lowhead pack is not part of the repository. Where it is installed
// (tools/assets/character_kit.py lowhead ...) the game root is the folder named by
// LUMINUMBRA_GAME_ROOT, or the working folder; elsewhere the test says so and skips.
TEST(CharacterModelsTest, TheInstalledLowheadPackIsAFigureForEveryRoleAndHidesItsHead) {
    const char* named = std::getenv("LUMINUMBRA_GAME_ROOT");
    const fs::path root = named ? fs::path(named) : fs::current_path();
    if (!fs::exists(root / kCharacterPacksDirectory / "lowhead" / kCharacterPackFile))
        GTEST_SKIP() << "no Lowhead pack installed below " << root.string();

    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(root, luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    for (const auto role : {CharacterRole::Player, CharacterRole::Visitor, CharacterRole::Villager}) {
        const auto* figure = models.Find("lowhead", role);
        ASSERT_NE(figure, nullptr) << RoleName(role);
        for (std::size_t move = 0; move < static_cast<std::size_t>(Move::Count); ++move)
            EXPECT_TRUE(figure->Has(static_cast<Move>(move))) << kMoveClips[move];
    }
    const auto* own = models.Find("lowhead", CharacterRole::Player);
    ASSERT_NE(own, nullptr);
    const auto head = own->HeadHidden(0);
    EXPECT_EQ(head.first % 3, 0u);
    EXPECT_GE(head.count, 3u * 5000u) << "the head and what hangs from it is thousands of triangles";
    EXPECT_TRUE(own->HandFrame(luminumbra::animation::MakeBindPose(own->skeleton())).has_value())
        << "the pack names a hand socket the kit has";
    const auto* other = models.Find("lowhead", CharacterRole::Visitor);
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->HeadHidden(0).count, 0u) << "other players keep their heads";
}

TEST(CharacterModelsTest, TheFigureKnowsItsHeadRangesAndWhereTheHandSocketIs) {
    const TempDir temp;
    InstallTester(temp.path(), R"(,"head_hidden":[{"first":30,"count":60},{"first":9,"count":6}])");
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    EXPECT_EQ(figure->HeadHidden(0), (IndexRange{30, 60}));
    EXPECT_EQ(figure->HeadHidden(1), (IndexRange{9, 6}));
    EXPECT_EQ(figure->HeadHidden(5), (IndexRange{9, 6})) << "a coarser level keeps the last";

    auto pose = luminumbra::animation::MakeBindPose(figure->skeleton());
    const auto at_rest = figure->HandFrame(pose);
    ASSERT_TRUE(at_rest.has_value()) << "the biped has a right grip";
    pose.joints[0].translation[1] += 1.0f;
    const auto lifted = figure->HandFrame(pose);
    ASSERT_TRUE(lifted.has_value());
    EXPECT_NEAR(Luminumbra::TestSupport::Value(lifted)[3].y - Luminumbra::TestSupport::Value(at_rest)[3].y, 1.0f, 1e-4f) << "the socket follows its joint";
    luminumbra::animation::Pose wrong;
    EXPECT_FALSE(figure->HandFrame(wrong).has_value()) << "not a pose of this skeleton";
}

TEST(CharacterModelsTest, ASocketTheKitDoesNotHaveLeavesTheHandEmpty) {
    const TempDir temp;
    InstallTester(temp.path(), R"(,"hand":"no_such_socket")");
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    EXPECT_FALSE(
        figure->HandFrame(luminumbra::animation::MakeBindPose(figure->skeleton())).has_value());
}

// The own view: the model of the race in the pose of the committed body, the head left out.
TEST(OwnBodyTest, DressesTheViewOfTheCommittedBodyWithTheModel) {
    const TempDir temp;
    InstallTester(temp.path(), R"(,"head_hidden":[{"first":30,"count":60}])");
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);

    auto host = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
    host->model = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 3.0f));
    host->yaw = 512;
    host->aiming_down_sights = true;
    OwnBody body;
    const App::FigureMotion motion;
    EXPECT_EQ(body.Dress(nullptr, host, motion, 0.1f), nullptr) << "no model, no change";
    EXPECT_EQ(body.Dress(figure, nullptr, motion, 0.1f), nullptr) << "no view, nothing to dress";
    EXPECT_FALSE(body.Hand().has_value());

    const auto dressed = body.Dress(figure, host, motion, 0.1f);
    ASSERT_NE(dressed, nullptr);
    EXPECT_EQ(dressed->palette.size(), 16u * figure->skeleton().joints.size());
    EXPECT_TRUE(host->palette.empty()) << "the host's own view is not touched";
    EXPECT_EQ(dressed->interior.first, 30u);
    EXPECT_EQ(dressed->interior.count, 60u);
    EXPECT_EQ(dressed->yaw, 512);
    EXPECT_TRUE(dressed->aiming_down_sights);
    EXPECT_FALSE(dressed->third_person);
    EXPECT_NEAR(dressed->model[3].x, 1.0f, 1e-5f);
    EXPECT_NEAR(dressed->model[3].y, 2.0f, 1e-5f);
    EXPECT_NEAR(dressed->model[3].z, 3.0f, 1e-5f);
    ASSERT_TRUE(body.Hand().has_value());
    EXPECT_GT(Luminumbra::TestSupport::Value(body.Hand()).y, 2.0) << "a hand is above the feet";

    host->model = glm::translate(glm::mat4(1.0f), glm::vec3(11.0f, 2.0f, 3.0f));
    const auto moved = body.Dress(figure, host, motion, 0.1f);
    ASSERT_TRUE(moved && body.Hand().has_value());
    EXPECT_NEAR(Luminumbra::TestSupport::Value(body.Hand()).x - dressed->model[3].x, 10.0, 1.0) << "the hand goes with the body";
    EXPECT_EQ(body.Dress(nullptr, host, motion, 0.1f), nullptr);
    EXPECT_FALSE(body.Hand().has_value()) << "no model: nothing in the socket";
}

// Only a player who really aims down sights changes how the held item is drawn: the dressed view
// carries the host's flag as it is, in every combination, and a body that cannot be drawn leaves
// no view selected at all, as before models.
TEST(OwnBodyTest, TheModelNeverChangesWhetherThePlayerIsAiming) {
    const TempDir temp;
    InstallTester(temp.path(), "");
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    OwnBody body;
    const App::FigureMotion motion;
    for (const bool aiming : {false, true}) {
        for (const bool third : {false, true}) {
            auto host = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
            host->aiming_down_sights = aiming;
            host->third_person = third;
            const auto dressed = body.Dress(figure, host, motion, 0.1f);
            ASSERT_NE(dressed, nullptr);
            EXPECT_EQ(dressed->aiming_down_sights, aiming)
                << "aiming " << aiming << " third " << third;
            EXPECT_EQ(dressed->third_person, third);
            EXPECT_EQ(dressed->eye_mm, host->eye_mm);
            EXPECT_EQ(dressed->camera_mm, host->camera_mm);
        }
    }
    EXPECT_EQ(
        body.Dress(nullptr, std::make_shared<Luminumbra::Rendering::BodyViewFrame>(), motion, 0.1f),
        nullptr)
        << "without a model nothing replaces the host's own view";
}

} // namespace
