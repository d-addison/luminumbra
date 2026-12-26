// The player's own choices, through the production GLFW callbacks, the settings bridge and
// the live body: mouse and controller buttons, conflicts, hold or toggle, invert look, and
// the saved file. The real screens are covered by ui/player_choices_screen_test.cpp.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/PlayerChoices.h"
#include "app/UiInputRouter.h"
#include "debug/DeveloperConsole.h"
#include "input/GamepadGate.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"
#include "player/LocalBodyHost.h"
#include "player/PlayerCommands.h"
#include "rendering/Camera.h"
#include "ui/ControlRows.h"
#include "ui/Rml_UIManager.h"
#include "ui/ScreenText.h"
#include "ui/WorldTypes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;
namespace body = luminumbra::body;
namespace Client = Luminumbra::Client;
using Client::InputAction;
using Client::Input::GamepadBindings;
using Client::Input::GamepadButton;
using luminumbra::core::SystemConfig;
using namespace Client::App;

std::size_t At(InputAction action) {
    return static_cast<std::size_t>(action);
}

struct Pad final : Client::Input::IGamepadBackend {
    Client::Input::GamepadRawState state;
    const char* Name() const override {
        return "test";
    }
    Client::Input::GamepadRawState Poll() override {
        return state;
    }
};

// The settings bridge as the client builds it, without a screen.
class PlayerChoicesTest : public testing::Test {
protected:
    void SetUp() override {
        glfw_ready_ = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(glfw_ready_) << "glfwInit failed";
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window_ = glfwCreateWindow(64, 64, "player_choices_test", nullptr, nullptr);
        ASSERT_NE(window_, nullptr);

        camera_ = std::make_unique<Luminumbra::Rendering::Camera>();
        body::BodyState initial;
        initial.key = {body::BodyKind::Avatar, 7, 1};
        initial.session_epoch = 1;
        initial.control_epoch = 1;
        player_ = std::make_unique<Client::LocalBodyHost>(*camera_, initial);

        bindings_.app = &app_;
        bindings_.router = &router_;
        bindings_.developerConsole = &console_;
        bindings_.in_world = true;
        bindings_.window_focused = true;
        bindings_.systemConfig = &config_;
        bindings_.windowState = &window_state_;
        bindings_.camera = &camera_;
        bindings_.localBody = player_.get();
        bindings_.uiManager = &ui_;
        glfwSetWindowUserPointer(window_, &bindings_);
        RefreshInputOwnership(window_);
        ASSERT_EQ(router_.Owner(), InputOwner::Gameplay);

        raw_.state.connected = true;
        raw_.state.device_id = 1;
        bridge_.BeginRebind = [this](const std::string& name) {
            for (const auto& def : Client::kInputActionDefs)
                if (name == def.name)
                    app_.hud.rebindCaptureAction = static_cast<int>(def.action);
        };
        WirePlayerChoices(bridge_,
                          {.app = app_,
                           .config = config_,
                           .pad = pad_,
                           .apply = [this] { player_->ApplyKeyBindings(config_); },
                           .set_color_vision = [this](const std::string& id) { vision_ = id; },
                           .set_language =
                               [this](const std::string& id) {
                                   language_ = id;
                               }});
    }

    void TearDown() override {
        player_.reset();
        if (window_)
            glfwDestroyWindow(window_);
        if (glfw_ready_)
            glfwTerminate();
    }

    void Mouse(int button, int action) {
        mouse_button_callback(window_, button, action, 0);
    }
    void Key(int key) {
        key_callback(window_, key, 0, GLFW_PRESS, 0);
        key_callback(window_, key, 0, GLFW_RELEASE, 0);
    }
    void PadFrame(std::initializer_list<GamepadButton> down) {
        raw_.state.buttons.reset();
        for (const auto button : down)
            raw_.state.buttons.set(static_cast<std::size_t>(button));
        (void)pad_.Poll(Client::Input::MakeGamepadGate(router_));
        DispatchUiNavigation(window_, pad_);
        RefreshInputOwnership(window_); // as every frame of the game does
    }

    bool glfw_ready_ = false;
    GLFWwindow* window_ = nullptr;
    ClientAppContext app_;
    UiInputRouter router_;
    Client::Debug::DeveloperConsole console_;
    SystemConfig config_;
    WindowState window_state_;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera_;
    std::unique_ptr<Client::Rml_UIManager> ui_;
    std::unique_ptr<Client::LocalBodyHost> player_;
    InputCallbackBindings bindings_;
    Pad raw_;
    Client::Input::GamepadInput pad_{raw_};
    Client::SettingsBridge bridge_;
    std::string vision_;
    std::string language_;
};

TEST_F(PlayerChoicesTest, AMouseButtonChosenInSettingsWorksInPlay) {
    bridge_.BeginRebind("Interact");
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    EXPECT_EQ(app_.hud.rebindCaptureAction, -1);
    EXPECT_EQ(app_.hud.rebindStatus, "");
    ASSERT_TRUE(config_.user().mouse_binds.contains("Interact"));
    EXPECT_EQ(config_.user().mouse_binds.at("Interact"), GLFW_MOUSE_BUTTON_4);
    EXPECT_NE(bridge_.GetKeybind("Interact"), "");
    EXPECT_FALSE(player_->DeviceHeld(InputAction::Interact)) << "the captured press is not a use";

    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    EXPECT_TRUE(player_->DeviceHeld(InputAction::Interact));
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    EXPECT_FALSE(player_->DeviceHeld(InputAction::Interact));
}

TEST_F(PlayerChoicesTest, AMouseButtonInUseIsRefusedAndNamed) {
    const auto mouse = Client::ResolveMouseButtons(config_);
    ASSERT_NE(mouse[At(InputAction::Use)], Client::kNoMouseButton);
    bridge_.BeginRebind("Guard");
    Mouse(mouse[At(InputAction::Use)], GLFW_PRESS);
    EXPECT_NE(app_.hud.rebindStatus.find(Client::ActionLabel(InputAction::Use)), std::string::npos)
        << app_.hud.rebindStatus;
    EXPECT_TRUE(config_.user().mouse_binds.empty());
}

TEST_F(PlayerChoicesTest, DeleteRemovesTheMouseButtonOfTheChosenAction) {
    bridge_.BeginRebind("Use");
    Key(GLFW_KEY_DELETE);
    EXPECT_EQ(app_.hud.rebindCaptureAction, -1);
    EXPECT_EQ(Client::ResolveMouseButtons(config_)[At(InputAction::Use)], Client::kNoMouseButton);
    EXPECT_FALSE(config_.user().keybinds.contains("Use")) << "Delete is not the new key";
}

TEST_F(PlayerChoicesTest, ControllerButtonsAndChordsAreCaptured) {
    // Put away starts as the pack button held.
    ASSERT_EQ(PadBindingOf(pad_.Bindings(), InputAction::PutAway),
              PadBindingOf(pad_.Bindings(), InputAction::Pack));
    PadFrame({});
    bridge_.BeginPadRebind("PutAway");
    PadFrame({});
    PadFrame({GamepadButton::RightBumper});
    EXPECT_GE(app_.hud.rebindCaptureAction, 0) << "a bumper may start a two-button binding";
    PadFrame({GamepadButton::RightBumper, GamepadButton::X});
    EXPECT_EQ(app_.hud.rebindCaptureAction, -1);
    EXPECT_EQ(app_.hud.rebindStatus, "");
    const PadBinding expected{GamepadButton::X, GamepadButton::RightBumper};
    EXPECT_EQ(PadBindingOf(pad_.Bindings(), InputAction::PutAway), expected) << "applied at once";
    EXPECT_EQ(PadBindingOf(ResolvePadBindings(config_), InputAction::PutAway), expected);

    PadFrame({});
    bridge_.BeginPadRebind("PutAway");
    Key(GLFW_KEY_DELETE);
    EXPECT_FALSE(PadBindingOf(ResolvePadBindings(config_), InputAction::PutAway));
}

TEST_F(PlayerChoicesTest, AControllerButtonInUseIsRefusedAndNamed) {
    PadFrame({});
    bridge_.BeginPadRebind("Guard");
    PadFrame({});
    PadFrame({GamepadButton::A});
    EXPECT_NE(app_.hud.rebindStatus.find(Client::ActionLabel(InputAction::Jump)), std::string::npos)
        << app_.hud.rebindStatus;
    EXPECT_TRUE(config_.user().pad_binds.empty());
}

TEST_F(PlayerChoicesTest, ResetAndCancelRestoreButtons) {
    bridge_.ControlsCheckpoint(false);
    ASSERT_EQ(BindMouseButton(config_, InputAction::Interact, GLFW_MOUSE_BUTTON_5), "");
    ASSERT_EQ(BindPadButton(config_, InputAction::Jump, std::nullopt), "");
    bridge_.ControlsCheckpoint(true);
    EXPECT_TRUE(config_.user().mouse_binds.empty());
    EXPECT_TRUE(config_.user().pad_binds.empty());

    ASSERT_EQ(BindPadButton(config_, InputAction::Jump, std::nullopt), "");
    bridge_.ResetControls();
    EXPECT_TRUE(PadBindingOf(pad_.Bindings(), InputAction::Jump));
}

TEST_F(PlayerChoicesTest, FieldsSaveAndApplyAtOnce) {
    bridge_.fields.at("setting_invert_look").write("setting_invert_look", true);
    EXPECT_TRUE(config_.user().invert_look);
    bridge_.fields.at("setting_color_vision")
        .write("setting_color_vision", std::string("tritanopia"));
    EXPECT_EQ(config_.user().color_vision, "tritanopia");
    EXPECT_EQ(vision_, "tritanopia");
    bridge_.fields.at("setting_language").write("setting_language", std::string("en-US"));
    EXPECT_EQ(config_.user().language, "en-US");
    EXPECT_EQ(language_, "en-US");
    for (const auto& def : Client::kInputActionDefs) {
        if (!Client::ListedInSettings(def.action) || !Client::BodyToggleable(def.action))
            continue;
        const auto id = ToggleFieldId(def.name);
        ASSERT_TRUE(bridge_.fields.contains(id)) << id;
        const bool before = std::get<bool>(bridge_.fields.at(id).read(id));
        bridge_.fields.at(id).write(id, !before);
        EXPECT_EQ(std::get<bool>(bridge_.fields.at(id).read(id)), !before) << id;
        EXPECT_EQ(config_.user().toggle_actions.at(def.name), !before) << id;
    }
}

TEST(PlayerChoicesRules, DefaultsHaveNoConflictAndEveryActionHasARow) {
    const SystemConfig config;
    EXPECT_EQ(DescribeButtonConflicts(config), "");
    const auto mouse = Client::ResolveMouseButtons(config);
    EXPECT_EQ(mouse, Client::DefaultMouseButtons());
    const auto pad = ResolvePadBindings(config);
    const auto defaults = GamepadBindings::Defaults();
    const auto order = Client::UI::ControlRowOrder();
    const std::set<InputAction> rows(order.begin(), order.end());
    EXPECT_EQ(rows.size(), order.size()) << "an action is listed twice";
    for (const auto& def : Client::kInputActionDefs) {
        EXPECT_EQ(PadBindingOf(pad, def.action), PadBindingOf(defaults, def.action)) << def.name;
        EXPECT_EQ(rows.contains(def.action), Client::ListedInSettings(def.action)) << def.name;
    }
}

TEST(PlayerChoicesRules, ControllerTextRoundTrips) {
    const PadBinding chord{GamepadButton::A, GamepadButton::LeftBumper};
    EXPECT_EQ(ParsePadBinding(PadBindingText(chord)), chord);
    const PadBinding plain{GamepadButton::DpadUp, std::nullopt};
    EXPECT_EQ(ParsePadBinding(PadBindingText(plain)), plain);
    EXPECT_FALSE(ParsePadBinding("LeftBumper+Nonsense"));
    EXPECT_EQ(PadBindingText(std::nullopt), "");
}

TEST(PlayerChoicesRules, ChoicesSurviveARestart) {
    const auto root = fs::temp_directory_path() /
                      ("player_choices_" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    SystemConfig config;
    config.user().mouse_binds["Interact"] = GLFW_MOUSE_BUTTON_4;
    config.user().pad_binds["Interact"] = "RightBumper+X";
    config.user().pad_binds["Jump"] = "";
    config.user().toggle_actions["Aim"] = true;
    config.user().invert_look = true;
    config.user().color_vision = "deuteranopia";
    config.user().language = "en-US";
    const auto file = root / "settings.json";
    ASSERT_TRUE(config.SaveUserOverlay(file));
    const auto loaded = SystemConfig::LoadFromRuntimeRoot(root, file);
    EXPECT_EQ(loaded.user().mouse_binds, config.user().mouse_binds);
    EXPECT_EQ(loaded.user().pad_binds, config.user().pad_binds);
    EXPECT_EQ(loaded.user().toggle_actions, config.user().toggle_actions);
    EXPECT_TRUE(loaded.user().invert_look);
    EXPECT_EQ(loaded.user().color_vision, "deuteranopia");
    EXPECT_EQ(loaded.user().language, "en-US");
    fs::remove_all(root);
}

} // namespace

TEST(PlayerChoicesRules, OldSavedButtonsStillLoadAndNewDefaultsGiveWay) {
    SystemConfig config;
    config.user().pad_binds["Jump"] = "RightBumper";
    config.user().pad_binds["ToggleFreeCamera"] = "DpadUp";
    config.user().pad_binds["Pack"] = "Y";
    config.user().pad_binds["Grab"] = "Back";
    const auto pad = ResolvePadBindings(config);
    EXPECT_EQ(pad.Get(InputAction::Jump), GamepadButton::RightBumper);
    EXPECT_EQ(pad.Get(InputAction::ToggleFreeCamera), GamepadButton::DpadUp);
    EXPECT_FALSE(pad.Get(InputAction::NextTool).has_value());
    EXPECT_FALSE(pad.Get(InputAction::InteractOther).has_value());
    EXPECT_EQ(pad.Get(InputAction::PutAway), GamepadButton::Y) << "it follows the pack";
    EXPECT_EQ(DescribeButtonConflicts(config), "");
}

TEST(PlayerChoicesRules, AToolActionCanBeMovedToAnyButtonOfTheTool) {
    SystemConfig config;
    ASSERT_EQ(BindPadButton(config, InputAction::TerrainDig, PadBinding{GamepadButton::X, {}}), "");
    EXPECT_EQ(ResolvePadBindings(config).Get(InputAction::TerrainDig), GamepadButton::X);
    EXPECT_NE(BindPadButton(config, InputAction::TerrainFill, PadBinding{GamepadButton::X, {}}), "")
        << "two actions of one tool";
}

TEST(PlayerChoicesRules, TheToolLineNamesTheToolAndItsButtons) {
    const auto button = [](InputAction action) {
        return std::string(action == InputAction::TerrainDig ? "RT" : "LT");
    };
    const std::string spade =
        Luminumbra::Client::App::PadToolLine(Client::Input::PadTool::Spade, button, "");
    EXPECT_NE(spade.find("Spade"), std::string::npos) << spade;
    EXPECT_NE(spade.find("<strong>RT</strong> dig"), std::string::npos) << spade;
    EXPECT_NE(spade.find("<strong>LT</strong> fill"), std::string::npos) << spade;
    const std::string seeds =
        Luminumbra::Client::App::PadToolLine(Client::Input::PadTool::Seeds, button, "wheat");
    EXPECT_NE(seeds.find("Seeds: wheat"), std::string::npos) << seeds;
}
