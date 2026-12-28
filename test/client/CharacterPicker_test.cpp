// The character screen of a new world: one race at a time, only the races a new player may begin
// as, an arrow each way that wraps, and the keys of a keyboard and a pad.

#include "ui/CharacterPicker.h"
#include "ui/CharacterPickerPage.h"

#include "game/PlayerRace.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

using Luminumbra::Client::UI::CharacterKey;
using Luminumbra::Client::UI::CharacterName;
using Luminumbra::Client::UI::CharacterOptions;
using Luminumbra::Client::UI::CharacterPicker;

std::string ShownId(const CharacterPicker& picker) {
    return picker.Shown() ? picker.Shown()->id : std::string("none");
}

} // namespace

TEST(CharacterPicker, ShowsTheRaceChosenNowWithTheOthersOneArrowAway) {
    CharacterPicker picker;
    picker.Reset({{"lowhead", "dipsnout"}, "dipsnout"});
    EXPECT_EQ(ShownId(picker), "dipsnout");
    EXPECT_EQ(picker.Shown()->name, "Dipsnout");
    EXPECT_TRUE(picker.HasArrows());
    EXPECT_EQ(picker.Neighbour(-1)->id, "lowhead");
    EXPECT_EQ(picker.Neighbour(1)->id, "lowhead");
}

TEST(CharacterPicker, AChoiceThatIsLockedShowsTheFirstRaceInstead) {
    CharacterPicker picker;
    picker.Reset({{"lowhead", "dipsnout"}, "someone_else"});
    EXPECT_EQ(ShownId(picker), "lowhead");
    EXPECT_EQ(picker.Count(), 2u);
}

TEST(CharacterPicker, TheArrowsWrapAtBothEnds) {
    CharacterPicker picker;
    picker.Reset({{"lowhead", "dipsnout", "third"}, "lowhead"});
    EXPECT_TRUE(picker.Step(-1));
    EXPECT_EQ(ShownId(picker), "third");
    EXPECT_TRUE(picker.Step(1));
    EXPECT_EQ(ShownId(picker), "lowhead");
    EXPECT_TRUE(picker.Step(1));
    EXPECT_EQ(ShownId(picker), "dipsnout");
}

TEST(CharacterPicker, OneRaceHasNoArrowsAndNoWhereToGo) {
    CharacterPicker picker;
    picker.Reset({{"lowhead"}, "lowhead"});
    EXPECT_FALSE(picker.HasArrows());
    EXPECT_EQ(picker.Neighbour(1), nullptr);
    EXPECT_FALSE(picker.Step(1));
    EXPECT_EQ(ShownId(picker), "lowhead");
    // The key still belongs to the screen, so a text field does not take it.
    EXPECT_TRUE(picker.Press(CharacterKey::Right));
    EXPECT_EQ(ShownId(picker), "lowhead");
}

TEST(CharacterPicker, NoStartableRaceShowsNothing) {
    CharacterPicker picker;
    picker.Reset({{}, "lowhead"});
    EXPECT_EQ(picker.Shown(), nullptr);
    EXPECT_EQ(picker.Count(), 0u);
    picker.Press(CharacterKey::Left);
    EXPECT_EQ(picker.Shown(), nullptr);
}

TEST(CharacterPicker, LeftAndRightMoveItAndOtherKeysDoNot) {
    CharacterPicker picker;
    picker.Reset({{"lowhead", "dipsnout"}, "lowhead"});
    EXPECT_TRUE(picker.Press(CharacterKey::Right));
    EXPECT_EQ(ShownId(picker), "dipsnout");
    EXPECT_TRUE(picker.Press(CharacterKey::Left));
    EXPECT_EQ(ShownId(picker), "lowhead");
    EXPECT_FALSE(picker.Press(CharacterKey::Other));
    EXPECT_EQ(ShownId(picker), "lowhead");
}

TEST(CharacterPicker, ARepeatedRaceIsListedOnce) {
    CharacterPicker picker;
    picker.Reset({{"lowhead", "lowhead", "", "dipsnout"}, "lowhead"});
    EXPECT_EQ(picker.Count(), 2u);
    EXPECT_FALSE(picker.Show("nobody"));
    EXPECT_TRUE(picker.Show("dipsnout"));
}

TEST(CharacterPicker, NamesAreTheRaceNamesWithACapital) {
    EXPECT_EQ(CharacterName("lowhead"), "Lowhead");
    EXPECT_EQ(CharacterName("dipsnout"), "Dipsnout");
    EXPECT_EQ(CharacterName("two_words"), "Two Words");
}

TEST(CharacterPicker, TheShippedTableOffersExactlyTheTwoStartingRaces) {
    Luminumbra::Client::PlayerRace race;
    std::vector<std::string> errors;
    ASSERT_TRUE(race.Load(LUMINUMBRA_SOURCE_ROOT, errors));
    CharacterPicker picker;
    picker.Reset({race.Startable(), "lowhead"});
    EXPECT_EQ(picker.Count(), 2u);
    EXPECT_EQ(picker.Shown()->name, "Lowhead");
    ASSERT_TRUE(picker.Step(1));
    EXPECT_EQ(picker.Shown()->name, "Dipsnout");
}

namespace {
std::string FileText(const char* relative) {
    std::ifstream in(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / relative, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
} // namespace

// The live figure reaches the page by a picture the style sheet knows by one name: when the two
// disagree the page shows nothing at all instead of the portrait.
TEST(CharacterPicker, ThePageShowsTheLivePictureUnderTheNameTheGameKeepsItBy) {
    const std::string name = Luminumbra::Client::UI::kLiveCharacterTexture;
    EXPECT_EQ(name, "live_character");
    const std::string sheet = FileText("data/ui/game_theme.rcss");
    EXPECT_NE(sheet.find(".character-figure.live { decorator: image(" + name + " contain); }"),
              std::string::npos);
    const std::string page = FileText("data/ui/world_creation.rml");
    EXPECT_NE(page.find("id=\"character_figure\""), std::string::npos)
        << "the element the picture is put on";
    // The figure is tall enough for a standing character.
    EXPECT_NE(sheet.find(".character-figure { height: 200dp;"), std::string::npos);
}
