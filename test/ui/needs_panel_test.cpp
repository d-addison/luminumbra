// The needs display on the shipped HUD page: quiet while all is well, then the row that matters.

#include "gtest/gtest.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <RmlUi/Core.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "app/GameScreens.h"
#include "app/NeedsPanel.h"
#include "ui/Rml_UIManager.h"

namespace fs = std::filesystem;

namespace {

using Luminumbra::Client::RmlUiManager;
using namespace Luminumbra::Client::App;

class NeedsPanelTest : public testing::Test {
protected:
    void SetUp() override {
        glfw_ready_ = glfwInit() == GLFW_TRUE;
        if (!glfw_ready_)
            GTEST_SKIP() << "glfwInit failed";
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window_ = glfwCreateWindow(800, 600, "needs_panel_test", nullptr, nullptr);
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

TEST_F(NeedsPanelTest, OnlyWhatIsLowIsOnTheScreen) {
    auto* page = Open("hud");
    ASSERT_NE(page, nullptr);
    auto* panel = page->GetElementById("needs_panel");
    ASSERT_NE(panel, nullptr);
    const auto row = [&](std::string_view need) {
        return panel->QuerySelector("[data-need=\"" + std::string(need) + "\"]");
    };
    for (const auto need : kNeedNames)
        ASSERT_NE(row(need), nullptr) << need;
    NeedsDisplay display;
    EXPECT_EQ(UpdateNeedsPanel(*panel, display, NeedValues{100, 100, 100, 100, 100}, "a", 0), "");
    EXPECT_TRUE(panel->IsClassSet("hidden"));

    EXPECT_NE(UpdateNeedsPanel(*panel, display, NeedValues{40, 100, 100, 100, 100}, "a", 1), "");
    EXPECT_FALSE(panel->IsClassSet("hidden"));
    EXPECT_FALSE(row("food")->IsClassSet("hidden"));
    EXPECT_TRUE(row("food")->IsClassSet("low"));
    EXPECT_TRUE(row("warmth")->IsClassSet("hidden"));
    ui_->Update();
    auto* bar = row("food")->QuerySelector(".hud-need-bar");
    ASSERT_NE(bar, nullptr);
    const float track = bar->GetParentNode()->GetBox().GetSize().x;
    EXPECT_GT(track, 0.0f);
    EXPECT_NEAR(bar->GetBox().GetSize().x, track * 0.4f, 1.0f);

    EXPECT_EQ(UpdateNeedsPanel(*panel, display, NeedValues{39, 100, 100, 100, 100}, "a", 2), "")
        << "a cue is heard once";
    (void)UpdateNeedsPanel(*panel, display, NeedValues{10, 100, 100, 100, 100}, "a", 3);
    EXPECT_TRUE(row("food")->IsClassSet("bad"));
    EXPECT_FALSE(row("food")->IsClassSet("low"));

    // A hit shows health for a moment, and no other need.
    (void)UpdateNeedsPanel(*panel, display, NeedValues{100, 100, 100, 100, 100}, "b", 10);
    EXPECT_TRUE(panel->IsClassSet("hidden"));
    (void)UpdateNeedsPanel(*panel, display, NeedValues{100, 100, 90, 90, 90}, "b", 11);
    EXPECT_FALSE(row("health")->IsClassSet("hidden"));
    EXPECT_FALSE(row("health")->IsClassSet("low"));
    EXPECT_TRUE(row("energy")->IsClassSet("hidden"));

    // No own body, such as in the free camera.
    EXPECT_EQ(UpdateNeedsPanel(*panel, display, std::nullopt, "a", 4), "");
    EXPECT_TRUE(panel->IsClassSet("hidden"));
}

TEST_F(NeedsPanelTest, TheDeathNoticeHasItsPlace) {
    auto* page = Open("hud");
    ASSERT_NE(page, nullptr);
    auto* notice = page->GetElementById("down_notice");
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->IsClassSet("hidden"));
    const auto* element = ui_->Documents().Hud().Find("down_notice");
    ASSERT_NE(element, nullptr);
    EXPECT_TRUE(element->essential);
}

TEST_F(NeedsPanelTest, ThePlayerCanMoveItButNotHideIt) {
    ASSERT_NE(Open("hud"), nullptr);
    const auto* element = ui_->Documents().Hud().Find("needs_panel");
    ASSERT_NE(element, nullptr);
    EXPECT_TRUE(element->essential);
}

} // namespace
