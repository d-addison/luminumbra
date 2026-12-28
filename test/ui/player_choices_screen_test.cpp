// The shipped settings and new-world screens in a live RmlUi context: every action has its
// row, only working world types are offered, and language and colours change at once.

#include "gtest/gtest.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>

#include "app/GameScreens.h"
#include "player/BindingRules.h"
#include "ui/Rml_UIManager.h"
#include "ui/WorldTypes.h"

namespace fs = std::filesystem;

namespace {

using Luminumbra::Client::RmlUiManager;

class PlayerChoicesScreenTest : public testing::Test {
protected:
    void SetUp() override {
        glfw_ready_ = glfwInit() == GLFW_TRUE;
        if (!glfw_ready_)
            GTEST_SKIP() << "glfwInit failed";
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window_ = glfwCreateWindow(800, 600, "player_choices_screen_test", nullptr, nullptr);
        if (!window_)
            GTEST_SKIP() << "glfwCreateWindow failed";
        glfwMakeContextCurrent(window_);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)))
            GTEST_SKIP() << "gladLoadGLLoader failed";
        ui_ = std::make_unique<RmlUiManager>(root_.string() + "/");
        ui_->Init(window_, nullptr);
        ASSERT_NE(ui_->GetContext(), nullptr);
        ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui_->Documents()));
    }
    void TearDown() override {
        if (ui_ && ui_->GetContext())
            ui_->Shutdown();
        ui_.reset();
        if (window_)
            glfwDestroyWindow(window_);
        if (glfw_ready_)
            glfwTerminate();
    }
    Rml::ElementDocument* Open(const std::string& name) {
        ui_->RequestLoadDocument(name + ".rml");
        ui_->Update();
        return ui_->GetContext()->GetDocument(name);
    }

    const fs::path root_ = fs::weakly_canonical(fs::path(LUMINUMBRA_SOURCE_ROOT));
    bool glfw_ready_ = false;
    GLFWwindow* window_ = nullptr;
    std::unique_ptr<RmlUiManager> ui_;
};

TEST_F(PlayerChoicesScreenTest, EveryActionHasARowForBothDevices) {
    std::string key;
    std::string button;
    Luminumbra::Client::SettingsBridge bridge;
    bridge.GetKeybind = [](const std::string&) {
        return std::string("K");
    };
    bridge.GetPadBinding = [](const std::string&) {
        return std::string("LB + A");
    };
    bridge.BeginRebind = [&](const std::string& action) {
        key = action;
    };
    bridge.BeginPadRebind = [&](const std::string& action) {
        button = action;
    };
    ui_->SetSettingsBridge(std::move(bridge));
    auto* settings = Open("settings");
    ASSERT_NE(settings, nullptr);
    for (const auto& def : Luminumbra::Client::kInputActionDefs) {
        const std::string name = def.name;
        auto* key_chip = settings->GetElementById("kb_" + name);
        auto* pad_chip = settings->GetElementById("pad_" + name);
        const bool listed = Luminumbra::Client::ListedInSettings(def.action);
        ASSERT_EQ(key_chip != nullptr, listed) << name;
        ASSERT_EQ(pad_chip != nullptr, listed) << name;
        if (!listed)
            continue;
        EXPECT_EQ(key_chip->GetInnerRML(), "K") << name;
        EXPECT_EQ(pad_chip->GetInnerRML(), "LB + A") << name;
        key_chip->Click();
        EXPECT_EQ(key, name);
        pad_chip->Click();
        EXPECT_EQ(button, name);
    }
}

TEST_F(PlayerChoicesScreenTest, OnlyWorldTypesWithAPresetAreOffered) {
    auto* page = Open("world_creation");
    ASSERT_NE(page, nullptr);
    auto* row = page->GetElementById("world_type_chips");
    auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(page->GetElementById("world_type"));
    ASSERT_NE(row, nullptr);
    ASSERT_NE(select, nullptr);
    const auto presets = root_ / "worlds/atlas/presets";
    std::set<std::string> files;
    for (const auto& entry : fs::directory_iterator(presets)) {
        const auto id = entry.path().stem().string();
        if (entry.path().extension() == ".json" && !id.starts_with("user_"))
            files.insert(id);
    }
    std::set<std::string> offered;
    for (int i = 0; i < row->GetNumChildren(); ++i) {
        auto* chip = row->GetChild(i);
        const auto id = chip->GetAttribute<Rml::String>("data-preset", "");
        EXPECT_TRUE(offered.insert(id).second) << id;
        EXPECT_FALSE(chip->GetInnerRML().empty()) << id;
        chip->Click();
        EXPECT_EQ(select->GetValue(), id) << "the chosen chip is what the new world uses";
    }
    EXPECT_EQ(offered, files);
    // A preset marked experimental is still offered, but after every other one and with a label.
    std::set<std::string> marked;
    for (const auto& id : files) {
        std::ifstream in(presets / (id + ".json"));
        const auto preset = nlohmann::json::parse(in, nullptr, false);
        if (preset.is_object() && preset.value("experimental", false))
            marked.insert(id);
    }
    EXPECT_FALSE(marked.empty()) << "the two landscape presets carry the marker";
    bool seen_marked = false;
    for (int i = 0; i < row->GetNumChildren(); ++i) {
        auto* chip = row->GetChild(i);
        const auto id = chip->GetAttribute<Rml::String>("data-preset", "");
        const bool is_marked = marked.contains(id);
        EXPECT_FALSE(seen_marked && !is_marked) << id << " is listed after an experimental preset";
        seen_marked = seen_marked || is_marked;
        const bool tagged = chip->GetInnerRML().find("preset-tag") != std::string::npos;
        EXPECT_EQ(tagged, is_marked) << id;
        if (is_marked) {
            EXPECT_NE(chip->GetInnerRML().find("Experimental"), std::string::npos) << id;
        }
    }
    EXPECT_FALSE(offered.contains("desert"));
    EXPECT_FALSE(offered.contains("frozen"));
}

TEST_F(PlayerChoicesScreenTest, ANewWorldHasWildfireOnlyWhenChosen) {
    auto* page = Open("world_creation");
    ASSERT_NE(page, nullptr);
    auto* rules = page->GetElementById("world_rules_row");
    ASSERT_NE(rules, nullptr);
    auto* wildfire =
        dynamic_cast<Rml::ElementFormControlSelect*>(page->GetElementById("world_wildfire"));
    ASSERT_NE(wildfire, nullptr);
    EXPECT_TRUE(rules->Contains(wildfire));
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().wildfire) << "off unless chosen";
    wildfire->SetValue("on");
    bool allowed = false;
    ui_->SetWorldCreationCallback([&](const std::string&,
                                      const std::string&,
                                      const std::string&,
                                      const std::vector<Luminumbra::Client::WorldGenParam>&) {
        allowed = ui_->GetWorldCreationPreviewState().wildfire;
    });
    auto* create = page->GetElementById("create_btn");
    ASSERT_NE(create, nullptr);
    create->Click();
    EXPECT_TRUE(allowed) << "the page is still readable when the world is requested";
    wildfire->SetValue("off");
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().wildfire);
}

TEST_F(PlayerChoicesScreenTest, ANewWorldIsGentleUnlessSurvivalIsChosen) {
    auto* page = Open("world_creation");
    ASSERT_NE(page, nullptr);
    auto* rules = page->GetElementById("world_rules_row");
    ASSERT_NE(rules, nullptr);
    auto* needs = dynamic_cast<Rml::ElementFormControlSelect*>(page->GetElementById("world_needs"));
    ASSERT_NE(needs, nullptr);
    EXPECT_TRUE(rules->Contains(needs));
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().survival);
    needs->SetValue("survival");
    EXPECT_TRUE(ui_->GetWorldCreationPreviewState().survival);
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().wildfire) << "each rule is its own choice";
    needs->SetValue("gentle");
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().survival);
}

TEST_F(PlayerChoicesScreenTest, PlayersHurtEachOtherInANewWorldUnlessTurnedOff) {
    auto* page = Open("world_creation");
    ASSERT_NE(page, nullptr);
    auto* rules = page->GetElementById("world_rules_row");
    auto* hurt =
        dynamic_cast<Rml::ElementFormControlSelect*>(page->GetElementById("world_players_hurt"));
    ASSERT_NE(rules, nullptr);
    ASSERT_NE(hurt, nullptr);
    EXPECT_TRUE(rules->Contains(hurt));
    EXPECT_TRUE(ui_->GetWorldCreationPreviewState().players_hurt);
    hurt->SetValue("off");
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().players_hurt);
    hurt->SetValue("on");
    EXPECT_TRUE(ui_->GetWorldCreationPreviewState().players_hurt);
}

TEST_F(PlayerChoicesScreenTest, HuntersAttackPlayersInANewWorldUnlessTurnedOff) {
    auto* page = Open("world_creation");
    ASSERT_NE(page, nullptr);
    auto* rules = page->GetElementById("world_rules_row");
    auto* attack =
        dynamic_cast<Rml::ElementFormControlSelect*>(page->GetElementById("world_hunters_attack"));
    ASSERT_NE(rules, nullptr);
    ASSERT_NE(attack, nullptr);
    EXPECT_TRUE(rules->Contains(attack));
    EXPECT_EQ(rules->GetInnerRML().find("animals always hurt"), std::string::npos);
    EXPECT_TRUE(ui_->GetWorldCreationPreviewState().hunters_attack);
    attack->SetValue("off");
    EXPECT_FALSE(ui_->GetWorldCreationPreviewState().hunters_attack);
    attack->SetValue("on");
    EXPECT_TRUE(ui_->GetWorldCreationPreviewState().hunters_attack);
}

TEST_F(PlayerChoicesScreenTest, LanguageChangesTheOpenScreenAndBack) {
    auto* settings = Open("settings");
    ASSERT_NE(settings, nullptr);
    const std::string english = settings->GetInnerRML();
    ui_->SetLanguage("qps-ploc");
    EXPECT_NE(settings->GetInnerRML(), english);
    ui_->SetLanguage("en-US");
    EXPECT_EQ(settings->GetInnerRML(), english);
}

TEST_F(PlayerChoicesScreenTest, ColourVisionChangesTheThemeAndSurvivesAThemeChange) {
    ASSERT_TRUE(ui_->SetThemeId("C"));
    const auto normal = ui_->CurrentTheme().colors;
    ui_->SetColorVision("deuteranopia");
    const auto changed = ui_->CurrentTheme().colors;
    EXPECT_NE(changed, normal);
    ASSERT_TRUE(ui_->SetThemeId("A"));
    ASSERT_TRUE(ui_->SetThemeId("C"));
    EXPECT_EQ(ui_->CurrentTheme().colors, changed);
    ui_->SetColorVision("default");
    EXPECT_EQ(ui_->CurrentTheme().colors, normal);
}

} // namespace
