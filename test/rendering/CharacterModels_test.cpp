// A character model installed as a local pack: which clip each way of moving picks, what a
// pack file may say, and a real compiled kit admitted as a figure.

#include "../support/OptionalValue.h"
#include "../support/UniqueTempPath.h"
#include "game/CharacterModels.h"
#include "game/CharacterMotion.h"
#include "game/CharacterPack.h"
#include "game/CharacterPreview.h"
#include "game/OwnBody.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "player/BodyView.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <entt/entt.hpp>
#include <filesystem>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>
#include <initializer_list>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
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

MoveInput Input(float speed) {
    MoveInput input;
    input.speed = speed;
    return input;
}

TEST(CharacterMotion, SpeedAndStancePickTheClip) {
    const MoveSpeeds speeds;
    EXPECT_EQ(ChooseMove(Input(0.0f), speeds), Move::Idle);
    EXPECT_EQ(ChooseMove(Input(1.0f), speeds), Move::Walk);
    EXPECT_EQ(ChooseMove(Input(speeds.jog), speeds), Move::Jog);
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
    EXPECT_FLOAT_EQ(ClipRate(Move::Run, 100.0f, speeds), kMaxClipRate);
    EXPECT_FLOAT_EQ(ClipRate(Move::Walk, 0.01f, speeds), kMinClipRate);
    EXPECT_FLOAT_EQ(ClipRate(Move::Crawl, 0.0f, speeds), 0.0f);
}

// Walks the speed through `speeds` one frame at a time, as a body would, and returns the moves
// shown, starting from `first` as the gait before.
std::vector<Move> Follow(const std::vector<float>& path, Move first, const MoveSpeeds& authored) {
    std::vector<Move> shown;
    Move previous = first;
    for (const float speed : path) {
        MoveInput input = Input(speed);
        input.previous = previous;
        const Move move = ChooseMove(input, authored);
        shown.push_back(move);
        previous = move;
    }
    return shown;
}

std::size_t Changes(const std::vector<Move>& shown) {
    std::size_t changes = 0;
    for (std::size_t i = 1; i < shown.size(); ++i)
        changes += shown[i] != shown[i - 1] ? 1u : 0u;
    return changes;
}

// The feet of a clip stand still on the ground when the body moves as fast as the clip was
// authored for, however fast the body goes: the speed of the foot at the ground is the speed of
// the clip's own ground travel (its authored speed) times the rate it plays at.
TEST(CharacterMotion, FeetAtTheGroundMoveAsFastAsTheBody) {
    const MoveSpeeds speeds;
    struct Case {
        float speed;
        Move gait;
    };
    for (const Case& c : {Case{1.0f, Move::Walk},
                          Case{2.5f, Move::Jog},
                          Case{3.6f, Move::Jog},
                          Case{4.0f, Move::Jog},
                          Case{5.0f, Move::Run},
                          Case{6.0f, Move::Run}}) {
        const Move move = ChooseMove(Input(c.speed), speeds);
        EXPECT_EQ(move, c.gait) << c.speed << " m/s";
        const float rate = ClipRate(move, c.speed, speeds);
        EXPECT_GT(rate, kMinClipRate) << "the clamp is not what holds the feet at " << c.speed;
        EXPECT_LT(rate, kMaxClipRate) << "the clamp is not what holds the feet at " << c.speed;
        EXPECT_NEAR(rate * AuthoredSpeed(move, speeds), c.speed, 1e-4f) << c.speed << " m/s";
    }
    // Every speed from a slow walk to the top run stays off the clamp in its own gait.
    for (float speed = 0.2f; speed <= 6.5f; speed += 0.05f) {
        const Move move = ChooseMove(Input(speed), speeds);
        const float rate = ClipRate(move, speed, speeds);
        EXPECT_GT(rate, kMinClipRate) << speed;
        EXPECT_LT(rate, kMaxClipRate) << speed;
    }
    // The stances follow their own authored speed. The defaults are stated here, not read back
    // from the configuration under test.
    EXPECT_FLOAT_EQ(speeds.crouch, 1.4f);
    EXPECT_FLOAT_EQ(speeds.crawl, 0.6f);
    EXPECT_NEAR(AuthoredSpeed(Move::CrouchWalk, speeds), 1.4f, 1e-6f);
    EXPECT_NEAR(AuthoredSpeed(Move::Crawl, speeds), 0.6f, 1e-6f);
    EXPECT_NEAR(ClipRate(Move::CrouchWalk, 1.4f, speeds), 1.0f, 1e-6f);
    EXPECT_NEAR(ClipRate(Move::CrouchWalk, 0.7f, speeds), 0.5f, 1e-6f);
    EXPECT_NEAR(ClipRate(Move::Crawl, 0.6f, speeds), 1.0f, 1e-6f);
    EXPECT_NEAR(ClipRate(Move::Crawl, 0.3f, speeds), 0.5f, 1e-6f);
}

TEST(CharacterMotion, AGaitChangeNeedsASpeedPastTheBoundaryAndDoesNotFlicker) {
    const MoveSpeeds speeds;
    // Around the walk to jog boundary at 2 m/s and the jog to run boundary halfway between the
    // jog and the run (4.8 m/s).
    for (const float boundary : {2.0f, 4.8f}) {
        std::vector<float> path;
        for (int frame = 0; frame < 60; ++frame)
            path.push_back(boundary + (frame % 2 ? 0.1f : -0.1f));
        const Move lower = boundary < 3.0f ? Move::Walk : Move::Jog;
        const Move upper = boundary < 3.0f ? Move::Jog : Move::Run;
        EXPECT_EQ(Changes(Follow(path, lower, speeds)), 0u) << "from below " << boundary;
        EXPECT_EQ(Follow(path, lower, speeds).front(), lower);
        EXPECT_EQ(Changes(Follow(path, upper, speeds)), 0u) << "from above " << boundary;
        EXPECT_EQ(Follow(path, upper, speeds).front(), upper);
        // Leaving the band changes the gait once, and coming back inside does not undo it.
        const auto up = Follow(
            {boundary - 0.3f, boundary + 0.3f, boundary + 0.1f, boundary - 0.1f}, lower, speeds);
        EXPECT_EQ(up, (std::vector<Move>{lower, upper, upper, upper}));
        const auto down = Follow(
            {boundary + 0.3f, boundary - 0.3f, boundary - 0.1f, boundary + 0.1f}, upper, speeds);
        EXPECT_EQ(down, (std::vector<Move>{upper, lower, lower, lower}));
    }
    EXPECT_EQ(Follow({6.0f}, Move::Walk, speeds).front(), Move::Run) << "a jump over the jog";
    EXPECT_EQ(Follow({1.0f}, Move::Run, speeds).front(), Move::Walk);
    // A walk gives way to the jog about 2 m/s and the jog to the run about halfway to it.
    EXPECT_EQ(ChooseMove(Input(1.9f), speeds), Move::Walk);
    EXPECT_EQ(ChooseMove(Input(2.1f), speeds), Move::Jog);
    EXPECT_EQ(ChooseMove(Input(4.7f), speeds), Move::Jog);
    EXPECT_EQ(ChooseMove(Input(4.9f), speeds), Move::Run);
}

TEST(CharacterMotion, AKitWithoutAJogSwitchesWhereTheRateChangesLeast) {
    MoveSpeeds speeds;
    speeds.jog = 0.0f;
    const float boundary = std::sqrt(speeds.walk * speeds.run);
    EXPECT_EQ(ChooseMove(Input(boundary - 0.3f), speeds), Move::Walk);
    EXPECT_EQ(ChooseMove(Input(boundary + 0.3f), speeds), Move::Run);
    // At the boundary the walk speeds up by as much as the run slows down.
    EXPECT_NEAR(ClipRate(Move::Walk, boundary, speeds) * ClipRate(Move::Run, boundary, speeds),
                1.0f,
                1e-4f);
    for (float speed = 0.2f; speed <= 6.5f; speed += 0.05f) {
        const Move move = ChooseMove(Input(speed), speeds);
        EXPECT_TRUE(move == Move::Walk || move == Move::Run) << speed;
        EXPECT_LT(ClipRate(move, speed, speeds), kMaxClipRate) << speed;
    }
    // It does not flicker there either.
    std::vector<float> path;
    for (int frame = 0; frame < 40; ++frame)
        path.push_back(boundary + (frame % 2 ? 0.05f : -0.05f));
    EXPECT_EQ(Changes(Follow(path, Move::Walk, speeds)), 0u);
    EXPECT_EQ(Changes(Follow(path, Move::Run, speeds)), 0u);
    // A kit with only a walk walks at any speed, and one without a walk starts with the jog.
    MoveSpeeds only_walk;
    only_walk.jog = 0.0f;
    only_walk.run = 0.0f;
    EXPECT_EQ(ChooseMove(Input(6.0f), only_walk), Move::Walk);
    MoveSpeeds no_walk;
    no_walk.walk = 0.0f;
    EXPECT_EQ(ChooseMove(Input(1.0f), no_walk), Move::Jog);
    // The clip the figure takes when the jog is missing from the model.
    const auto has = [](std::initializer_list<Move> moves) {
        return [moves](Move move) {
            return std::ranges::find(moves, move) != moves.end();
        };
    };
    EXPECT_EQ(ResolveMove(Move::Jog, has({Move::Idle, Move::Walk, Move::Run})), Move::Run);
    EXPECT_EQ(ResolveMove(Move::Jog, has({Move::Idle, Move::Walk})), Move::Walk);
    EXPECT_EQ(ResolveMove(Move::Run, has({Move::Idle, Move::Walk, Move::Jog})), Move::Jog);
}

TEST(CharacterMotion, AuthoredSpeedsExistOnlyForLocomotionClips) {
    const MoveSpeeds speeds;
    for (const Move move : {Move::Idle, Move::Crouch, Move::Grip, Move::WallPull})
        EXPECT_EQ(AuthoredSpeed(move, speeds), 0.0f) << ClipOf(move);
    for (const Move move : {Move::Walk, Move::Jog, Move::Run, Move::CrouchWalk, Move::Crawl})
        EXPECT_GT(AuthoredSpeed(move, speeds), 0.0f) << ClipOf(move);
    EXPECT_EQ(ClipRate(Move::Walk, std::nanf(""), speeds), 1.0f);
    MoveSpeeds none;
    none.walk = 0.0f;
    EXPECT_EQ(ClipRate(Move::Walk, 3.0f, none), 1.0f) << "no authored speed: play as authored";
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

TEST(CharacterPack, ReadsTheAuthoredSpeedOfEachLocomotionClip) {
    CharacterPack pack;
    std::vector<std::string> errors;
    const std::string text =
        R"({"schema":"luminumbra.character_pack.v1","race":"dipsnout",
            "clip_speeds_m_s":{"walk":1.25,"jog":3.6,"run":6,"crouch_walk":1.42,"crawl":0.6},
            "roles":{"player":{"kit":"a/rig.body_rig.manifest.json"}}})";
    ASSERT_TRUE(ParseCharacterPack(text, pack, errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_FLOAT_EQ(pack.clip_speeds.walk, 1.25f);
    EXPECT_FLOAT_EQ(pack.clip_speeds.jog, 3.6f);
    EXPECT_FLOAT_EQ(pack.clip_speeds.run, 6.0f);
    EXPECT_FLOAT_EQ(pack.clip_speeds.crouch_walk, 1.42f);
    EXPECT_FLOAT_EQ(pack.clip_speeds.crawl, MoveSpeeds{}.crawl);
    CharacterPack without;
    ASSERT_TRUE(ParseCharacterPack(kGoodPack, without, errors));
    EXPECT_EQ(without.clip_speeds, CharacterClipSpeeds{}) << "a pack may state none";
}

TEST(CharacterPack, RefusesAClipSpeedThatIsNotAPositiveFiniteNumber) {
    const auto parse = [](const std::string& speeds) {
        CharacterPack pack;
        std::vector<std::string> errors;
        const bool ok = ParseCharacterPack(
            R"({"schema":"luminumbra.character_pack.v1","race":"dipsnout","clip_speeds_m_s":)" +
                speeds + R"(,"roles":{"player":{"kit":"a/rig.body_rig.manifest.json"}}})",
            pack,
            errors);
        return std::pair{ok, errors};
    };
    EXPECT_TRUE(parse(R"({"walk":1.25})").first);
    for (const char* bad : {R"({"walk":0})",
                            R"({"walk":-1.25})",
                            R"({"run":"fast"})",
                            R"({"jog":null})",
                            R"({"crawl":true})",
                            R"({"run":1e999})",
                            R"({"run":21})",
                            R"({"sprint":9})",
                            R"([1.25])",
                            R"(3.6)"}) {
        const auto [ok, errors] = parse(bad);
        EXPECT_FALSE(ok) << bad;
        EXPECT_FALSE(errors.empty()) << bad;
    }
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

constexpr const char* kTesterSpeeds = R"("clip_speeds_m_s":{"walk":1.25,"run":6.0},)";

// A compiled biped installed as the pack "tester" below `root`. `fields` are more fields of its
// player role, `speeds` is the pack's clip_speeds_m_s member with its comma ("" for none), and
// `clips` are the clips of the kit.
void InstallTester(const fs::path& root,
                   const std::string& fields = {},
                   const std::string& speeds = kTesterSpeeds,
                   const std::vector<std::string>& clips = {"idle", "walk", "run"},
                   const std::string& race = "tester",
                   bool with_visitor = false) {
    const auto pack = root / kCharacterPacksDirectory / race;
    fs::create_directories(pack);
    Luminumbra::BodyKitFixture::WriteBipedSources(pack, clips);
    testing::internal::CaptureStderr();
    EXPECT_TRUE(process_gltf_checked((pack / "rig.gltf").string(), (pack / "rig.lmesh").string()));
    (void)testing::internal::GetCapturedStderr();
    fs::remove(pack / "rig.gltf");
    fs::remove(pack / "rig.body_rig_source.json");
    constexpr const char* kVisitor =
        R"(,"visitor":{"kit":"rig.body_rig.manifest.json","hand":"grip_r"})";
    Write(pack / kCharacterPackFile,
          R"({"schema":"luminumbra.character_pack.v1","race":")" + race + R"(",)" + speeds +
              R"("roles":{"player":{"kit":"rig.body_rig.manifest.json")" + fields + "}" +
              (with_visitor ? kVisitor : "") + "}}");
}

TEST(CharacterModelsTest, SameRaceResidentsHaveTheirOwnPacksAndNeverSupplyAPlayer) {
    const TempDir temp;
    InstallTester(temp.path());
    const auto packs = temp.path() / kCharacterPacksDirectory;
    luminumbra::game::RaceBodies races;
    std::vector<std::string> errors;
    ASSERT_TRUE(races.Parse(
        R"({"schema":"luminumbra.race_bodies.v1","races":{"tester":{"selectable":true}}})",
        errors));
    CharacterModels models;
    for (const char* name : {"one", "two"}) {
        const auto dir = packs / name;
        fs::copy(packs / "tester", dir, fs::copy_options::recursive);
        Write(dir / kCharacterPackFile,
              std::string(R"({"schema":"luminumbra.character_pack.v1","race":"tester",)") +
                  kTesterSpeeds + R"("roles":{"villager":{"kit":"rig.body_rig.manifest.json",)" +
                  R"("albedo":"skin.ltex"}}})");
        ASSERT_TRUE(models.LoadPack(dir, races, errors)) << (errors.empty() ? "" : errors.front());
    }
    ASSERT_EQ(models.size(), 2u);
    EXPECT_TRUE(models.FirstRace().empty());
    EXPECT_EQ(models.Find("tester", CharacterRole::Player), nullptr);
    EXPECT_EQ(models.Find("tester", CharacterRole::Visitor), nullptr);
    EXPECT_EQ(models.FindResident("missing"), nullptr);
    models.AssignTextureSets(4);
    const auto* one = models.FindResident("one");
    const auto* two = models.FindResident("two");
    ASSERT_NE(one, nullptr);
    ASSERT_NE(two, nullptr);
    EXPECT_EQ(one->race(), two->race());
    EXPECT_NE(one->mesh(), two->mesh());
    EXPECT_NE(one->textureSet(), two->textureSet());
    EXPECT_TRUE(one->Has(Move::Idle));
    EXPECT_TRUE(two->Has(Move::Walk));
    ASSERT_TRUE(models.LoadPack(packs / "tester", races, errors));
    const auto* player = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(player, nullptr);
    EXPECT_NE(player, one);
    EXPECT_NE(player, two);
    EXPECT_EQ(models.FindResident("tester"), nullptr);
    EXPECT_EQ(models.FindResident("two"), two);
    EXPECT_FALSE(models.LoadPack(packs / "one", races, errors));
    EXPECT_EQ(models.size(), 3u);

    // The directory scan sees the same three figures, whatever the discovery order.
    CharacterModels scanned;
    errors.clear();
    ASSERT_EQ(scanned.Load(temp.path(), races, errors), 3u);
    EXPECT_TRUE(errors.empty());
    EXPECT_NE(scanned.FindResident("one"), nullptr);
    EXPECT_NE(scanned.FindResident("two"), nullptr);
    EXPECT_EQ(scanned.FirstRace(), "tester");
}

TEST(CharacterModelsTest, AnInstalledKitBecomesAFigureThatPicksItsClips) {
    const TempDir temp;
    InstallTester(temp.path());

    CharacterModels models;
    std::vector<std::string> errors;
    luminumbra::game::RaceBodies table;
    ASSERT_TRUE(table.Parse(
        R"({"schema":"luminumbra.race_bodies.v1","races":{"tester":{"selectable":true}}})",
        errors));
    ASSERT_EQ(models.Load(temp.path(), table, errors), 1u)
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
    EXPECT_EQ(visitors.FigureFor(key), figure) << "the first selectable pack is the default";
    visitors.SetRace(key, "nobody");
    EXPECT_EQ(visitors.FigureFor(key), nullptr) << "an uninstalled race stays a box";
}

TEST(CharacterModelsTest, PacksNamedForTheVillagersLoadWithTheShippedTable) {
    const TempDir temp;
    luminumbra::game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(LUMINUMBRA_SOURCE_ROOT, errors));
    for (const std::string race : {"sen", "ilo"}) {
        ASSERT_TRUE(table.Has(race));
        InstallTester(temp.path(), {}, kTesterSpeeds, {"idle", "walk", "run"}, race);
    }
    CharacterModels models;
    ASSERT_EQ(models.Load(temp.path(), table, errors), 2u)
        << (errors.empty() ? "" : errors.front());
    EXPECT_TRUE(errors.empty());
    for (const std::string race : {"sen", "ilo"}) {
        const auto* figure = models.Find(race, CharacterRole::Visitor);
        ASSERT_NE(figure, nullptr) << race;
        EXPECT_TRUE(figure->Has(Move::Walk)) << race;
        EXPECT_FALSE(figure->mesh().empty()) << race;
    }
    EXPECT_EQ(models.Find("nobody", CharacterRole::Visitor), nullptr);
    VisitorFigures visitors;
    visitors.Use(&models, "");
    const luminumbra::body::BodyKey key{luminumbra::body::BodyKind::Avatar, 3, 1};
    EXPECT_EQ(visitors.FigureFor(key), nullptr);
    InstallTester(temp.path(), {}, kTesterSpeeds, {"idle", "walk", "run"}, "lowhead");
    CharacterModels mixed;
    ASSERT_EQ(mixed.Load(temp.path(), table, errors), 3u);
    visitors.Use(&mixed, "");
    const auto* lowhead = mixed.Find("lowhead", CharacterRole::Visitor);
    ASSERT_NE(lowhead, nullptr);
    EXPECT_EQ(visitors.FigureFor(key), lowhead);
    visitors.SetRace(key, "ilo");
    const auto* ilo = mixed.Find("ilo", CharacterRole::Visitor);
    ASSERT_NE(ilo, nullptr);
    EXPECT_EQ(visitors.FigureFor(key), ilo);
    visitors.SetRace(key, "dipsnout");
    EXPECT_EQ(visitors.FigureFor(key), nullptr);
}

// A kit's clips play at the speed the pack says they were authored at, not at the body's gait
// speed: at that ground speed they play at their own rate.
TEST(CharacterModelsTest, ClipsPlayAtGroundSpeedOverTheirAuthoredSpeed) {
    const TempDir temp;
    InstallTester(temp.path(),
                  "",
                  R"("clip_speeds_m_s":{"walk":1.25,"jog":3.0,"run":6.0},)",
                  {"idle", "walk", "jog", "run"});
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    EXPECT_FLOAT_EQ(figure->speeds().walk, 1.25f);
    EXPECT_FLOAT_EQ(figure->speeds().jog, 3.0f);
    EXPECT_FLOAT_EQ(figure->speeds().run, 6.0f);
    EXPECT_FLOAT_EQ(figure->speeds().crouch, 0.0f) << "no such clip in the kit";
    App::FigurePlay play;
    luminumbra::animation::Pose pose;
    App::FigureMotion motion;
    motion.speed = 2.5f;
    figure->Pose(motion, 0.0f, play, pose);
    EXPECT_EQ(play.gait, static_cast<std::uint8_t>(Move::Jog)) << "2.5 m/s is the jog";
    const float before = play.time;
    figure->Pose(motion, 0.01f, play, pose);
    // 2.5 m/s over a jog authored at 3 m/s: five sixths of the clip's own time.
    EXPECT_NEAR(play.time - before, 0.01f * 2.5f / 3.0f, 1e-6f);
}

// Walking into a jog and into a run goes on from the same point of the step: the feet do not
// start the cycle again.
TEST(CharacterModelsTest, ChangingGaitKeepsThePhaseOfTheStep) {
    const TempDir temp;
    InstallTester(temp.path(),
                  "",
                  R"("clip_speeds_m_s":{"walk":1.25,"jog":3.6,"run":6.0},)",
                  {"idle", "walk", "jog", "run"});
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    App::FigurePlay play;
    luminumbra::animation::Pose pose;
    App::FigureMotion motion;
    motion.speed = 1.25f;
    const float walk_length = figure->duration(Move::Walk);
    ASSERT_GT(walk_length, 0.0f);
    const float frame = walk_length / 8.0f;
    for (int i = 0; i < 3; ++i)
        figure->Pose(motion, frame, play, pose);
    const float walking = play.time / walk_length;
    ASSERT_GT(walking, 0.2f);
    ASSERT_LT(walking, 0.8f);
    for (const Move gait : {Move::Jog, Move::Run, Move::Walk}) {
        motion.speed = gait == Move::Jog ? 3.0f : gait == Move::Run ? 5.5f : 1.0f;
        const float before = play.time / figure->duration(gait == Move::Jog   ? Move::Walk
                                                          : gait == Move::Run ? Move::Jog
                                                                              : Move::Run);
        figure->Pose(motion, 0.0f, play, pose);
        const float after = play.time / figure->duration(gait);
        EXPECT_NEAR(after, before, 1e-4f) << ClipOf(gait);
        EXPECT_EQ(play.gait, static_cast<std::uint8_t>(gait));
    }
    EXPECT_EQ(play.gait, static_cast<std::uint8_t>(Move::Walk));
}

// Standing still, crouching and the grip are not gaits: nothing of the last gait is held then.
TEST(CharacterModelsTest, AGaitIsRememberedOnlyWhileTheBodyKeepsOne) {
    const TempDir temp;
    InstallTester(temp.path());
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    App::FigurePlay play;
    luminumbra::animation::Pose pose;
    App::FigureMotion motion;
    motion.speed = 6.0f;
    figure->Pose(motion, 0.01f, play, pose);
    EXPECT_EQ(play.gait, static_cast<std::uint8_t>(Move::Run));
    motion.speed = 0.0f;
    figure->Pose(motion, 0.01f, play, pose);
    EXPECT_EQ(play.gait, 0u);
}

// A kit with a locomotion clip whose speed the pack does not give would slide its feet: the pack
// is refused with the clip named, and the stand-in stays.
TEST(CharacterModelsTest, AClipWithoutAuthoredSpeedRefusesThePack) {
    const std::vector<std::string> speeds{
        "",
        R"("clip_speeds_m_s":{"walk":1.25},)",
        R"("clip_speeds_m_s":{"run":6.0},)",
        R"("clip_speeds_m_s":{"walk":1.25,"run":6.0,"jog":3.6},)"};
    for (std::size_t i = 0; i < speeds.size(); ++i) {
        const TempDir temp;
        InstallTester(temp.path(), "", speeds[i]);
        CharacterModels models;
        std::vector<std::string> errors;
        const std::size_t made = models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors);
        // The last pack states a speed for a clip the kit does not have: that is harmless.
        if (i + 1 == speeds.size()) {
            EXPECT_EQ(made, 1u) << (errors.empty() ? "" : errors.front());
            continue;
        }
        EXPECT_EQ(made, 0u) << "case " << i;
        ASSERT_FALSE(errors.empty()) << "case " << i;
        EXPECT_NE(errors.front().find("clip_speeds_m_s"), std::string::npos) << errors.front();
    }
}

void CheckPackFigures(const CharacterModels& models, const std::string& race) {
    SCOPED_TRACE(race);
    const auto* own = models.Find(race, CharacterRole::Player);
    const auto* other = models.Find(race, CharacterRole::Visitor);
    ASSERT_NE(own, nullptr);
    ASSERT_NE(other, nullptr);
    EXPECT_NE(own, other);
    EXPECT_EQ(models.Find(race, CharacterRole::Villager), other);
    EXPECT_EQ(other->HeadHidden(0).count, 0u) << "other players keep their heads";
    for (const auto* figure : {own, other}) {
        EXPECT_FALSE(figure->mesh().empty());
        const auto pose = luminumbra::animation::MakeBindPose(figure->skeleton());
        EXPECT_TRUE(figure->HandFrame(pose).has_value());
        for (std::size_t move = 0; move < static_cast<std::size_t>(Move::Count); ++move) {
            if (static_cast<Move>(move) == Move::Jog)
                continue;
            EXPECT_TRUE(figure->Has(static_cast<Move>(move))) << kMoveClips[move];
        }
    }
}

// Always exercise both roles on generated kits. Also check any locally installed deliveries.
TEST(CharacterModelsTest, EveryInstalledPackIsAFigureForEveryRoleAndHidesItsHead) {
    const TempDir temp;
    luminumbra::game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(LUMINUMBRA_SOURCE_ROOT, errors));
    const std::vector<std::string> races{"lowhead", "dipsnout", "sen", "ilo"};
    const std::vector<std::string> clips{
        "idle", "walk", "run", "crouch", "crouch_walk", "crawl", "grip", "wall_pull"};
    for (const auto& race : races) {
        ASSERT_TRUE(table.Has(race)) << race;
        InstallTester(temp.path(),
                      R"(,"hand":"grip_r","head_hidden":[{"first":0,"count":3}])",
                      R"("clip_speeds_m_s":{"walk":1.25,"run":6,"crouch_walk":1.8,"crawl":0.9},)",
                      clips,
                      race,
                      true);
    }
    CharacterModels generated;
    ASSERT_EQ(generated.Load(temp.path(), table, errors), 2u * races.size())
        << (errors.empty() ? "" : errors.front());
    EXPECT_TRUE(errors.empty());
    for (const auto& race : races) {
        ASSERT_NO_FATAL_FAILURE(CheckPackFigures(generated, race));
        EXPECT_EQ(generated.Find(race, CharacterRole::Player)->HeadHidden(0), (IndexRange{0, 3}));
    }

    const auto named = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_GAME_ROOT");
    const fs::path root = named ? fs::path(*named) : fs::current_path();
    for (const auto& race : races) {
        const auto pack = root / kCharacterPacksDirectory / race;
        if (!fs::exists(pack / kCharacterPackFile))
            continue;
        CharacterModels installed;
        ASSERT_TRUE(installed.LoadPack(pack, table, errors))
            << (errors.empty() ? "" : errors.front());
        ASSERT_EQ(installed.size(), 2u);
        ASSERT_NO_FATAL_FAILURE(CheckPackFigures(installed, race));
        const auto head = installed.Find(race, CharacterRole::Player)->HeadHidden(0);
        EXPECT_EQ(head.first % 3, 0u) << race;
        EXPECT_GE(head.count, 3u * 5000u)
            << race << ": the head and what hangs from it is thousands of triangles";
    }
}

TEST(CharacterModelsTest, BothInstalledResidentsHaveAnIdleAndAWalkOfTheirOwn) {
    const char* named = std::getenv("LUMINUMBRA_GAME_ROOT");
    const fs::path root = named ? fs::path(named) : fs::current_path();
    const auto packs = root / kCharacterPacksDirectory;
    if (!fs::exists(packs / "villager_a") && !fs::exists(packs / "villager_b"))
        GTEST_SKIP() << "no resident packs installed below " << root.string();

    CharacterModels models;
    std::vector<std::string> errors;
    for (const char* name : {"villager_a", "villager_b"}) {
        ASSERT_TRUE(models.LoadPack(packs / name, luminumbra::game::RaceBodies{}, errors))
            << (errors.empty() ? "" : errors.front());
        const auto* figure = models.FindResident(name);
        ASSERT_NE(figure, nullptr);
        EXPECT_TRUE(figure->Has(Move::Idle));
        EXPECT_TRUE(figure->Has(Move::Walk));
        EXPECT_EQ(models.Find(figure->race(), CharacterRole::Player), nullptr);
        EXPECT_EQ(models.Find(figure->race(), CharacterRole::Visitor), nullptr);
    }
    EXPECT_EQ(models.size(), 2u);
    EXPECT_NE(models.FindResident("villager_a")->mesh(), models.FindResident("villager_b")->mesh());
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
    EXPECT_NEAR(Luminumbra::TestSupport::Value(lifted)[3].y -
                    Luminumbra::TestSupport::Value(at_rest)[3].y,
                1.0f,
                1e-4f)
        << "the socket follows its joint";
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
    EXPECT_NEAR(Luminumbra::TestSupport::Value(body.Hand()).x - dressed->model[3].x, 10.0, 1.0)
        << "the hand goes with the body";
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

TEST(CharacterModelsTest, TorsoMountsExtractBindPositionsAndExcludeHeadSubtree) {
    const TempDir temp;
    InstallTester(temp.path());
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    const auto* figure = models.Find("tester", CharacterRole::Player);
    ASSERT_NE(figure, nullptr);

    // GenerateBiped places hips at y=0.95 and spine at y=1.15 with non-identity inverseBind.
    const auto torso = figure->Torso(glm::mat4(1.0f), {});
    EXPECT_GE(torso.pelvis.joint, 0);
    EXPECT_GE(torso.spine.joint, 0);
    EXPECT_NE(torso.pelvis.joint, torso.spine.joint);
    EXPECT_NEAR(torso.pelvis.bind.y, 0.95f, 1e-4f);
    EXPECT_NEAR(torso.spine.bind.y, 1.15f, 1e-4f);

    // Synthetic companion checks: exclude neck and head descendants, reject degenerate
    // inverseBind matrices, and fall back to a valid torso joint when one role is missing.
    const auto makeJoint = [](std::int32_t parent, float y) {
        luminumbra::animation::SkeletonJoint joint;
        joint.parentIndex = parent;
        joint.inverseBind[13] = -y;
        return joint;
    };
    luminumbra::animation::Skeleton skeleton;
    skeleton.joints.push_back(makeJoint(-1, 0.90f)); // 0: hips
    skeleton.joints.push_back(makeJoint(0, 1.10f));  // 1: spine
    skeleton.joints.push_back(makeJoint(1, 1.50f));  // 2: neck
    skeleton.joints.push_back(makeJoint(2, 1.65f));  // 3: head
    skeleton.joints.push_back(makeJoint(3, 1.60f));  // 4: jaw (child of head)

    const auto makeCompanion =
        [](std::initializer_list<std::pair<const char*, std::uint32_t>> pairs) {
            luminumbra::body::RigCompanion companion;
            auto geometry = std::make_shared<luminumbra::body::RigGeometry>();
            auto visual = std::make_shared<luminumbra::body::RigVisualBinding>();
            for (const auto& [name, jointIdx] : pairs) {
                luminumbra::body::RigRole role;
                role.id = name;
                const auto roleIdx = static_cast<std::uint16_t>(geometry->roles.size());
                geometry->roles.push_back(std::move(role));
                luminumbra::body::RigBinding binding;
                binding.role = roleIdx;
                binding.joint = jointIdx;
                visual->bindings.push_back(std::move(binding));
            }
            companion.geometry = std::move(geometry);
            companion.visual = std::move(visual);
            return companion;
        };

    int head = -1;
    App::FigureMount pelvis;
    App::FigureMount spine;
    const auto badHeadMounts =
        makeCompanion({{"hips", 0u}, {"neck", 2u}, {"head", 3u}, {"spine", 2u}, {"chest", 4u}});
    CharacterModels::ResolveTorsoMounts(skeleton, badHeadMounts, head, pelvis, spine);
    EXPECT_EQ(head, 3);
    EXPECT_EQ(pelvis.joint, 0);
    EXPECT_NEAR(pelvis.bind.y, 0.90f, 1e-5f);
    EXPECT_NE(spine.joint, 2) << "neck belongs to the hidden head subtree";
    EXPECT_NE(spine.joint, 3) << "head belongs to the hidden head subtree";
    EXPECT_NE(spine.joint, 4) << "head descendants belong to the hidden head subtree";
    EXPECT_EQ(spine.joint, 0) << "missing valid spine falls back to animated pelvis";
    EXPECT_NEAR(spine.bind.y, 1.10f, 1e-5f);

    for (const char* role : {"torso", "trunk"}) {
        CharacterModels::ResolveTorsoMounts(
            skeleton, makeCompanion({{role, 1u}}), head, pelvis, spine);
        ASSERT_EQ(pelvis.joint, 1) << role;
        EXPECT_EQ(spine.joint, pelvis.joint) << role;
        EXPECT_NEAR(pelvis.bind.y, 1.10f, 1e-5f) << role;
        EXPECT_NEAR(spine.bind.y - pelvis.bind.y, 0.20f, 1e-5f) << role;
    }

    // Degenerate (singular and underflowing) inverseBind matrices must never emit NaN/Inf.
    auto broken = skeleton;
    for (float& value : broken.joints[0].inverseBind)
        value = 0.0f;
    for (float& value : broken.joints[1].inverseBind)
        value = 0.0f;
    broken.joints[1].inverseBind[0] = 1e-20f;
    broken.joints[1].inverseBind[5] = 1e-20f;
    broken.joints[1].inverseBind[10] = 1e-20f;
    broken.joints[1].inverseBind[15] = 1.0f;
    const auto normalBindings = makeCompanion({{"hips", 0u}, {"spine", 1u}, {"head", 3u}});
    CharacterModels::ResolveTorsoMounts(broken, normalBindings, head, pelvis, spine);
    EXPECT_EQ(pelvis.joint, -1);
    EXPECT_EQ(spine.joint, -1);
    EXPECT_TRUE(std::isfinite(pelvis.bind.x) && std::isfinite(pelvis.bind.y) &&
                std::isfinite(pelvis.bind.z));
    EXPECT_TRUE(std::isfinite(spine.bind.x) && std::isfinite(spine.bind.y) &&
                std::isfinite(spine.bind.z));

    // When only spine has a valid inverseBind, pelvis falls back to the animated spine joint.
    broken.joints[1] = makeJoint(0, 1.20f);
    CharacterModels::ResolveTorsoMounts(broken, normalBindings, head, pelvis, spine);
    EXPECT_EQ(spine.joint, 1);
    EXPECT_NEAR(spine.bind.y, 1.20f, 1e-5f);
    EXPECT_EQ(pelvis.joint, 1);
    EXPECT_NEAR(pelvis.bind.y, 1.00f, 1e-5f);
}

TEST(OwnBodyTest, TorsoUsesInstalledFigureAndRejectsReloadedOrForeignScene) {
    const TempDir temp;
    InstallTester(temp.path(), "", std::string(kTesterSpeeds) + R"("scale":1.25,)");

    OwnBody body;
    auto host = std::make_shared<Luminumbra::Rendering::BodyViewFrame>();
    host->model = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 3.0f));
    const App::FigureMotion motion;
    const luminumbra::body::BodyState state;

    {
        CharacterModels models;
        std::vector<std::string> errors;
        ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
            << (errors.empty() ? "" : errors.front());
        const auto* figure = models.Find("tester", CharacterRole::Player);
        ASSERT_NE(figure, nullptr);

        const auto dressed = body.Dress(figure, host, motion, 0.1f);
        ASSERT_NE(dressed, nullptr);

        const auto expected = figure->Torso(glm::mat4(1.0f), {});
        const auto torso = body.Torso(host->model, state, figure);
        EXPECT_EQ(torso.pelvis.joint, expected.pelvis.joint);
        EXPECT_EQ(torso.spine.joint, expected.spine.joint);
        EXPECT_NEAR(torso.pelvis.bind.y, 0.95f, 1e-4f);
        EXPECT_NEAR(torso.spine.bind.y, 1.15f, 1e-4f);
        EXPECT_EQ(torso.palette.size(), 16u * figure->skeleton().joints.size());
        EXPECT_NEAR(torso.model[0].x, 1.25f, 1e-5f);
        EXPECT_NEAR(torso.model[3].x, 1.0f, 1e-5f);
        EXPECT_NEAR(torso.model[3].y, 2.0f, 1e-5f);

        // A scene that does not own the body entity must not reuse the dressed palette.
        entt::registry otherScene;
        const auto foreign = body.Torso(otherScene, host->model, state, figure);
        EXPECT_FALSE(body.ShownIn(otherScene));
        EXPECT_TRUE(foreign.palette.empty());
        EXPECT_EQ(foreign.pelvis.joint, -1);

        // A freshly reloaded CharacterModels yields a different pointer: do not reuse old palette.
        CharacterModels reloaded;
        ASSERT_EQ(reloaded.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
        const auto* fresh = reloaded.Find("tester", CharacterRole::Player);
        ASSERT_NE(fresh, nullptr);
        ASSERT_NE(fresh, figure);
        const auto mismatched = body.Torso(host->model, state, fresh);
        EXPECT_TRUE(mismatched.palette.empty());
        EXPECT_EQ(mismatched.pelvis.joint, -1);
    }

    // `models` is now destroyed; Torso must fall back cleanly without dereferencing stale state.
    const auto afterDestroy = body.Torso(host->model, state, nullptr);
    EXPECT_TRUE(afterDestroy.palette.empty());
    EXPECT_EQ(afterDestroy.pelvis.joint, -1);
    EXPECT_NEAR(afterDestroy.model[3].x, 1.0f, 1e-5f);
}

} // namespace

// The character page's live figure. The drawing itself needs a renderer; what it is told does
// not: where the figure faces, how it turns, how large it is in the picture, and which model
// stands on the page.
TEST(CharacterPreviewTest, TheFigureTurnsByItselfAndADragTurnsItByHand) {
    PreviewSpin spin;
    spin.Advance(1.0f);
    EXPECT_NEAR(spin.yaw(), PreviewSpin::kRadiansPerSecond, 1e-5f);
    spin.Drag(100.0f);
    const float dragged = spin.yaw();
    EXPECT_NEAR(
        dragged, PreviewSpin::kRadiansPerSecond + 100.0f * PreviewSpin::kRadiansPerPixel, 1e-4f);
    EXPECT_TRUE(spin.resting());
    spin.Advance(1.0f);
    EXPECT_FLOAT_EQ(spin.yaw(), dragged) << "the slow turn waits while the hand has it";
    spin.Advance(PreviewSpin::kRestSeconds);
    EXPECT_FALSE(spin.resting());
    spin.Advance(1.0f);
    EXPECT_GT(spin.yaw(), dragged) << "and goes on after it has waited";
    spin.Reset();
    spin.Drag(-10.0f);
    EXPECT_GE(spin.yaw(), 0.0f);
    EXPECT_LT(spin.yaw(), 6.2832f) << "a turn the other way stays within one round";
    spin.Reset();
    EXPECT_FLOAT_EQ(spin.yaw(), 0.0f);
    EXPECT_FALSE(spin.resting());
}

TEST(CharacterPreviewTest, TheFigureFillsTheSameShareOfThePictureInAnyFrame) {
    for (const int frame_height : {512, 720, 1080, 1440}) {
        const glm::vec3 front(0.0f, 0.0f, 1.0f);
        const auto shot = ShootFigure({8.0f, 5.0f, 8.0f}, front, 1.8f, frame_height);
        const float half_frame = std::tan(glm::radians(shot.frame_fov_degrees) * 0.5f);
        const float distance = glm::length(shot.target - shot.eye);
        // Rows of the frame from the figure's middle to its top, against the picture's half.
        const float rows = 0.9f / distance / half_frame * (static_cast<float>(frame_height) * 0.5f);
        EXPECT_NEAR(rows / (static_cast<float>(kPreviewHeight) * 0.5f), 0.88f, 0.01f)
            << frame_height;
        EXPECT_FLOAT_EQ(shot.target.y, 5.9f) << "level with the middle of the figure";
        EXPECT_FLOAT_EQ(shot.eye.y, shot.target.y);
    }
}

TEST(CharacterPreviewTest, TheCameraLooksAlongTheDirectionAskedAndTheFigureFacesIt) {
    for (const glm::vec3 front : {glm::vec3(0, 0, 1),
                                  glm::vec3(1, 0, 0),
                                  glm::vec3(0, 0, -1),
                                  glm::normalize(glm::vec3(1, 0, 1))}) {
        const auto shot = ShootFigure({0.0f, 0.0f, 0.0f}, front, 1.6f, 1080);
        const float yaw = glm::radians(shot.yaw_degrees);
        EXPECT_NEAR(std::cos(yaw), front.x, 1e-5f);
        EXPECT_NEAR(std::sin(yaw), front.z, 1e-5f);
        EXPECT_LT(glm::dot(glm::normalize(shot.target - shot.eye), front), 1.0f + 1e-5f);
        EXPECT_GT(glm::dot(glm::normalize(glm::vec3(shot.target.x, 0, shot.target.z) -
                                          glm::vec3(shot.eye.x, 0, shot.eye.z)),
                           front),
                  0.999f);
        const glm::quat turn = glm::angleAxis(shot.facing, glm::vec3(0.0f, 1.0f, 0.0f));
        const glm::vec3 faces = turn * glm::vec3(0.0f, 0.0f, 1.0f);
        EXPECT_NEAR(glm::dot(faces, front), -1.0f, 1e-5f)
            << "the front of the figure to the camera";
    }
}

TEST(CharacterPreviewTest, ThePictureIsCutFromAFrameThatIsLargeEnough) {
    EXPECT_TRUE(PreviewFits(kPreviewWidth, kPreviewHeight));
    EXPECT_TRUE(PreviewFits(1920, 1080));
    EXPECT_FALSE(PreviewFits(kPreviewWidth - 1, kPreviewHeight));
    EXPECT_FALSE(PreviewFits(kPreviewWidth, kPreviewHeight - 1));
    EXPECT_FALSE(PreviewFits(800, 500));
}

namespace {
std::size_t Figures(const CharacterPreview& preview) {
    return preview.scene().view<Luminumbra::Components::SkinnedMeshComponent>().size();
}
} // namespace

TEST(CharacterPreviewTest, AnInstalledModelStandsOnThePageAndAMissingOneLeavesThePortrait) {
    const TempDir temp;
    InstallTester(temp.path());
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u)
        << (errors.empty() ? "" : errors.front());
    const luminumbra::game::RaceBodies races;

    CharacterPreview preview;
    EXPECT_FALSE(preview.Showing());
    preview.Show("tester");
    EXPECT_FALSE(preview.Showing()) << "nothing is bound yet";
    preview.Bind(&models, &races);
    preview.Show("nobody");
    EXPECT_FALSE(preview.Showing()) << "a race without a model keeps its portrait";
    EXPECT_EQ(Figures(preview), 0u);

    preview.Show("tester");
    ASSERT_TRUE(preview.Showing());
    EXPECT_EQ(preview.race(), "tester");
    const auto* figure = models.Find("tester", CharacterRole::Visitor);
    ASSERT_NE(figure, nullptr);
    const auto view = preview.scene().view<Luminumbra::Components::SkinnedMeshComponent>();
    ASSERT_EQ(view.size(), 1u);
    for (const auto entity : view) {
        EXPECT_EQ(view.get<Luminumbra::Components::SkinnedMeshComponent>(entity).meshPath,
                  figure->mesh());
    }
    // Showing the same race again keeps the figure and its turn; another race starts afresh.
    preview.Advance(1.0f);
    const float turned = preview.spin().yaw();
    preview.Show("tester");
    EXPECT_FLOAT_EQ(preview.spin().yaw(), turned);
    preview.Show("nobody");
    EXPECT_FALSE(preview.Showing());
    EXPECT_EQ(Figures(preview), 0u) << "the old figure is gone";
    preview.Show("tester");
    EXPECT_FLOAT_EQ(preview.spin().yaw(), 0.0f);
    preview.Hide();
    EXPECT_FALSE(preview.Showing());
    EXPECT_EQ(Figures(preview), 0u);
}

TEST(CharacterPreviewTest, ReloadKeepsTheDisplayedSkeletonUntilThePreviewChanges) {
    const TempDir temp;
    InstallTester(temp.path());
    std::optional<CharacterModels> models;
    models.emplace();
    std::vector<std::string> errors;
    const luminumbra::game::RaceBodies races;
    ASSERT_EQ(models->Load(temp.path(), races, errors), 1u);
    CharacterPreview preview;
    preview.Bind(&*models, &races);
    preview.Show("tester");
    ASSERT_TRUE(preview.Showing());
    using Player = luminumbra::animation::AnimationPlayerComponent;
    const auto& scene = preview.scene();
    const auto entity = *scene.view<const Player>().begin();
    std::weak_ptr<const luminumbra::animation::Skeleton> old =
        scene.get<Player>(entity).skeleton_owner;
    models.emplace();
    ASSERT_EQ(models->Load(temp.path(), races, errors), 1u);
    ASSERT_FALSE(old.expired());
    EXPECT_EQ(scene.get<Player>(entity).skeleton, old.lock().get());
    preview.Show("tester");
    ASSERT_TRUE(preview.Showing());
    EXPECT_TRUE(old.expired());
    const auto* current = models->Find("tester", CharacterRole::Visitor);
    ASSERT_NE(current, nullptr);
    const auto replacement = *scene.view<const Player>().begin();
    EXPECT_EQ(scene.get<Player>(replacement).skeleton, &current->skeleton());
}

TEST(CharacterPreviewTest, TheFigureIsAsTallAsItsRaceAndTheDefaultWhenTheRaceIsUnknown) {
    const TempDir temp;
    InstallTester(temp.path());
    CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_EQ(models.Load(temp.path(), luminumbra::game::RaceBodies{}, errors), 1u);
    luminumbra::game::RaceBodies races;
    CharacterPreview preview;
    preview.Bind(&models, &races);
    preview.Show("tester");
    EXPECT_NEAR(preview.HeightMeters(), 1.8f, 1e-4f) << "the race table's default";
    EXPECT_NEAR(glm::dot(preview.Rotation({0, 0, 1}) * glm::vec3(0, 0, 1), glm::vec3(0, 0, -1)),
                1.0f,
                1e-5f);
    preview.Drag(100.0f);
    EXPECT_LT(glm::dot(preview.Rotation({0, 0, 1}) * glm::vec3(0, 0, 1), glm::vec3(0, 0, -1)), 0.9f)
        << "a drag turns the figure away from the camera";
}
