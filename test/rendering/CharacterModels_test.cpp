// A character model installed as a local pack: which clip each way of moving picks, what a
// pack file may say, and a real compiled kit admitted as a figure.

#include "../support/UniqueTempPath.h"
#include "game/CharacterModels.h"
#include "game/CharacterMotion.h"
#include "game/CharacterPack.h"
#include "luminumbra_common/game/RaceBodies.h"
#include <filesystem>
#include <fstream>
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
    EXPECT_TRUE(refused(with_kit("a\\b.json")));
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

TEST(CharacterModelsTest, AnInstalledKitBecomesAFigureThatPicksItsClips) {
    const TempDir temp;
    const auto pack = temp.path() / kCharacterPacksDirectory / "tester";
    fs::create_directories(pack);
    Luminumbra::BodyKitFixture::WriteBipedSources(pack, {"idle", "walk", "run"});
    testing::internal::CaptureStderr();
    ASSERT_TRUE(process_gltf_checked((pack / "rig.gltf").string(), (pack / "rig.lmesh").string()));
    (void)testing::internal::GetCapturedStderr();
    fs::remove(pack / "rig.gltf");
    fs::remove(pack / "rig.body_rig_source.json");
    Write(pack / kCharacterPackFile,
          R"({"schema":"luminumbra.character_pack.v1","race":"tester",
              "roles":{"player":{"kit":"rig.body_rig.manifest.json"}}})");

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

} // namespace
