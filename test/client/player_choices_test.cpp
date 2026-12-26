// The player's own choices, through the production GLFW callbacks, the settings bridge and
// the live body: mouse and controller buttons, conflicts, hold or toggle, invert look, and
// the saved file. The real screens are covered by ui/player_choices_screen_test.cpp.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/ClientAppContext.h"
#include "app/HearthUse.h"
#include "app/HudGameState.h"
#include "app/InputCallbacks.h"
#include "app/PlantUse.h"
#include "app/PlayerChoices.h"
#include "app/PlayerVerbs.h"
#include "app/UiInputRouter.h"
#include "debug/DeveloperConsole.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/world/GameSession.h"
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
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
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
        WireChoices();
    }

    void WireChoices() {
        bridge_ = {};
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
    void EnterWater() {
        body::BodyState swimmer;
        swimmer.key = {body::BodyKind::Avatar, 7, 1};
        swimmer.session_epoch = 1;
        swimmer.control_epoch = 1;
        swimmer.medium = static_cast<std::uint8_t>(body::SurfaceMode::Swim);
        player_->Resync(swimmer);
        PadFrame({});
    }
    void Key(int key) {
        key_callback(window_, key, 0, GLFW_PRESS, 0);
        key_callback(window_, key, 0, GLFW_RELEASE, 0);
    }
    Client::Input::GamepadFrame PadFrame(std::initializer_list<GamepadButton> down) {
        raw_.state.buttons.reset();
        for (const auto button : down) {
            raw_.state.buttons.set(static_cast<std::size_t>(button));
        }
        RefreshInputOwnership(window_);
        const auto gate = Client::Input::MakeGamepadGate(router_);
        const auto frame = PollGamepad(window_, pad_, gate, glfwGetTime());
        RefreshInputOwnership(window_);
        if (gate.revision == router_.Revision()) {
            player_->ApplyGamepadFrame(frame, 0.016);
        }
        return frame;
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
    EXPECT_EQ(PadBindingOf(ResolvePadBindings(config_), InputAction::PutAway), expected);
    EXPECT_NE(app_.hud.rebindStatus.find("put away"), std::string::npos);
}

TEST_F(PlayerChoicesTest, ClearingPackCannotRemoveEitherRoute) {
    PadFrame({});
    bridge_.BeginPadRebind("Pack");
    Key(GLFW_KEY_DELETE);
    EXPECT_NE(app_.hud.rebindStatus.find("pack"), std::string::npos);
    EXPECT_TRUE(config_.user().pad_binds.empty());
    config_.user().pad_binds["Pack"] = "";
    const auto repaired = ResolvePadBindings(config_);
    EXPECT_EQ(repaired.Get(InputAction::Pack), GamepadButton::Back);
    EXPECT_EQ(repaired.Get(InputAction::PutAway), GamepadButton::Back);
    EXPECT_NE(bridge_.GetKeybindStatus().find("pack"), std::string::npos);
    config_.user().pad_binds["PutAway"] = "";
    EXPECT_EQ(ResolvePadBindings(config_).Get(InputAction::PutAway), GamepadButton::Back);
    EXPECT_NE(bridge_.GetKeybindStatus().find("put away"), std::string::npos);
    config_.user().pad_binds["Pack"] = "Y";
    config_.user().pad_binds["Grab"] = "Back";
    const auto swapped = ResolvePadBindings(config_);
    EXPECT_EQ(swapped.Get(InputAction::Pack), GamepadButton::Y);
    EXPECT_EQ(swapped.Get(InputAction::PutAway), GamepadButton::Y);
    EXPECT_EQ(swapped.Get(InputAction::Grab), GamepadButton::Back);
}

TEST_F(PlayerChoicesTest, CaptureRequiresTheBumperOnThePrimaryPress) {
    PadFrame({});
    bridge_.BeginPadRebind("PutAway");
    PadFrame({GamepadButton::RightBumper});
    PadFrame({GamepadButton::X});
    EXPECT_LT(app_.hud.rebindCaptureAction, 0);
    EXPECT_FALSE(app_.hud.rebindStatus.empty());
    EXPECT_TRUE(config_.user().pad_binds.empty());
    PadFrame({});
    bridge_.BeginPadRebind("PutAway");
    PadFrame({GamepadButton::RightBumper, GamepadButton::X});
    EXPECT_EQ(bridge_.GetPadBinding("PutAway"), "RB + X");
}

TEST_F(PlayerChoicesTest, UnsafeGesturesAreRefusedDuringCaptureAndRestoredOnLoad) {
    using Button = GamepadButton;
    PadFrame({});
    bridge_.BeginPadRebind("TerrainDig");
    PadFrame({Button::RightBumper});
    PadFrame({Button::RightBumper, Button::LeftBumper});
    EXPECT_NE(app_.hud.rebindStatus.find("guard"), std::string::npos);
    PadFrame({});
    bridge_.BeginPadRebind("Grab");
    PadFrame({Button::LeftBumper});
    PadFrame({});
    EXPECT_NE(app_.hud.rebindStatus.find("fly down"), std::string::npos);
    PadFrame({});
    bridge_.BeginPadRebind("NoclipUp");
    PadFrame({Button::Y});
    EXPECT_NE(app_.hud.rebindStatus.find("grab"), std::string::npos);
    EXPECT_TRUE(config_.user().pad_binds.empty());

    const auto defaults = GamepadBindings::Defaults();
    constexpr auto unsafe = std::to_array<std::pair<InputAction, const char*>>({
        {InputAction::TerrainDig, "RightBumper+LeftBumper"},
        {InputAction::Grab, "LeftBumper"},
        {InputAction::NoclipUp, "Y"},
    });
    for (const auto& [action, text] : unsafe) {
        SystemConfig saved;
        const auto& def = Client::kInputActionDefs[At(action)];
        saved.user().pad_binds[def.name] = text;
        saved.user().pad_binds["Interact"] = "RightBumper+X";
        const auto repaired = ResolvePadBindings(saved);
        EXPECT_NE(DescribeButtonConflicts(saved).find(Client::ActionLabel(action)),
                  std::string::npos);
        for (const auto& other : Client::kInputActionDefs) {
            if (other.action == InputAction::Interact) {
                EXPECT_EQ(PadBindingText(PadBindingOf(repaired, other.action)), "RightBumper+X");
            } else {
                EXPECT_EQ(PadBindingOf(repaired, other.action),
                          PadBindingOf(defaults, other.action))
                    << other.name;
            }
        }
    }
}

TEST(PlayerChoicesRules, PlainVerbCannotTakeAChordModifierEvenWithoutVerticalMotion) {
    SystemConfig config;
    config.user().pad_binds["NoclipDown"] = "";
    const PadBinding bumper{GamepadButton::LeftBumper, std::nullopt};
    const auto refused = BindPadButton(config, InputAction::Grab, bumper);
    EXPECT_NE(refused.find("lean"), std::string::npos);
    config.user().pad_binds["Grab"] = "LeftBumper";
    const auto repaired = ResolvePadBindings(config);
    EXPECT_EQ(repaired.Get(InputAction::Grab), GamepadButton::Y);
    EXPECT_FALSE(repaired.Get(InputAction::NoclipDown));
    EXPECT_EQ(repaired.Modifier(InputAction::LeanRight), GamepadButton::LeftBumper);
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

TEST_F(PlayerChoicesTest, RebindingWaterCannotReviveRejectedDig) {
    auto& saved = config_.user().pad_binds;
    saved["Pack"] = "Y";
    saved["Grab"] = "Back";
    saved["Jump"] = "";
    const auto unrelated = saved;
    saved["TerrainDig"] = "RightBumper+DpadLeft";
    WireChoices();
    EXPECT_EQ(bridge_.GetPadBinding("TerrainDig"), "RT");
    EXPECT_EQ(saved, unrelated);
    EXPECT_NE(app_.hud.rebindStatus.find("dig terrain"), std::string::npos);

    PadFrame({});
    bridge_.BeginPadRebind("FarmWater");
    PadFrame({GamepadButton::RightBumper});
    PadFrame({GamepadButton::RightBumper, GamepadButton::X});
    ASSERT_EQ(bridge_.GetPadBinding("FarmWater"), "RB + X");
    EXPECT_EQ(bridge_.GetPadBinding("TerrainDig"), "RT");
    EXPECT_FALSE(pad_.Bindings().Modifier(InputAction::TerrainDig));
    EXPECT_FALSE(saved.contains("TerrainDig"));
    bridge_.ControlsCheckpoint(true);
    EXPECT_EQ(saved, unrelated);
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

TEST_F(PlayerChoicesTest, SavedToolChordWorksInEitherReleaseOrder) {
    config_.user().pad_binds["NextTool"] = "RightBumper+X";
    pad_.SetBindings(ResolvePadBindings(config_));
    const auto chord = PadBindingOf(pad_.Bindings(), InputAction::NextTool);
    ASSERT_TRUE(chord);
    ASSERT_TRUE(chord->modifier);
    EXPECT_EQ(bridge_.GetPadBinding("NextTool"), PadBindingLabel(chord));
    EXPECT_TRUE(bridge_.GetKeybindStatus().empty());
    PadFrame({});
    EXPECT_TRUE(PadFrame({GamepadButton::A}).pressed.test(At(InputAction::Jump)));
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
    for (const auto action : {InputAction::FarmPlant, InputAction::TerrainDig}) {
        PadFrame({*chord->modifier});
        EXPECT_FALSE(PadFrame({*chord->modifier, chord->button}).pressed.any());
        if (action == InputAction::FarmPlant) {
            EXPECT_FALSE(PadFrame({chord->button}).held.any());
            EXPECT_TRUE(PadFrame({}).pressed.test(At(InputAction::NextTool)));
        } else {
            EXPECT_TRUE(PadFrame({*chord->modifier}).pressed.test(At(InputAction::NextTool)));
            EXPECT_FALSE(PadFrame({}).pressed.any());
        }
        EXPECT_EQ(pad_.Tool(), Client::Input::ToolOf(action));
        const auto trigger = [&](Client::Input::GamepadAxis axis, InputAction expected) {
            auto& pressure = raw_.state.axes[static_cast<std::size_t>(axis)];
            pressure = 1.0f;
            const auto frame = PadFrame({});
            EXPECT_TRUE(frame.pressed.test(At(expected)));
            EXPECT_EQ(frame.pressed.count(), 1u);
            pressure = 0.0f;
            EXPECT_FALSE(PadFrame({}).pressed.any());
        };
        trigger(Client::Input::GamepadAxis::RightTrigger, action);
        trigger(Client::Input::GamepadAxis::LeftTrigger,
                action == InputAction::FarmPlant ? InputAction::FarmCycleSpecies
                                                 : InputAction::TerrainFill);
    }
}

TEST(PlayerChoicesRules, ToolsCannotTakeCyclingOrWorldInteractions) {
    for (const auto button :
         {GamepadButton::RightBumper, GamepadButton::DpadDown, GamepadButton::DpadUp}) {
        SystemConfig config;
        const PadBinding conflict{button, std::nullopt};
        EXPECT_FALSE(BindPadButton(config, InputAction::TerrainDig, conflict).empty());
        EXPECT_TRUE(config.user().pad_binds.empty());
        config.user().pad_binds["TerrainDig"] = PadBindingText(conflict);
        const auto pad = ResolvePadBindings(config);
        EXPECT_EQ(pad.Get(InputAction::TerrainDig), GamepadButton::RightTrigger);
        EXPECT_EQ(pad.Get(InputAction::NextTool), GamepadButton::RightBumper);
        EXPECT_EQ(pad.Get(InputAction::Interact), GamepadButton::DpadDown);
        EXPECT_EQ(pad.Get(InputAction::InteractOther), GamepadButton::DpadUp);
        EXPECT_NE(DescribeButtonConflicts(config).find("dig terrain"), std::string::npos);
    }
}

TEST_F(PlayerChoicesTest, OldCameraButtonOnlyExitsAndLeavesFireAvailable) {
    config_.user().pad_binds["ToggleFreeCamera"] = "DpadUp";
    pad_.SetBindings(ResolvePadBindings(config_));
    PadFrame({});
    const auto fire = PadFrame({GamepadButton::DpadUp});
    EXPECT_TRUE(fire.pressed.test(At(InputAction::InteractOther)));
    EXPECT_FALSE(fire.held.test(At(InputAction::ToggleFreeCamera)));
    EXPECT_FALSE(app_.hud.freeCamera.active());
    PadFrame({});
    Key(GLFW_KEY_P);
    ASSERT_TRUE(app_.hud.freeCamera.active());
    PadFrame({});
    PadFrame({GamepadButton::B});
    EXPECT_TRUE(app_.hud.freeCamera.active());
    PadFrame({GamepadButton::DpadUp});
    EXPECT_FALSE(app_.hud.freeCamera.active());
    EXPECT_FALSE(PadFrame({GamepadButton::DpadUp}).held.any());
}

TEST_F(PlayerChoicesTest, CameraButtonsMustBeDistinctAndCanMove) {
    const PadBinding back{GamepadButton::B, std::nullopt};
    const PadBinding chord{GamepadButton::B, GamepadButton::RightBumper};
    EXPECT_FALSE(BindPadButton(config_, InputAction::Screenshot, back).empty());
    EXPECT_FALSE(BindPadButton(config_, InputAction::Screenshot, chord).empty());
    config_.user().pad_binds["Screenshot"] = "B";
    const auto repaired = ResolvePadBindings(config_);
    EXPECT_EQ(repaired.Get(InputAction::Screenshot), GamepadButton::A);
    EXPECT_EQ(repaired.Get(InputAction::ToggleFreeCamera), GamepadButton::B);
    EXPECT_FALSE(DescribeButtonConflicts(config_).empty());
    config_.user().pad_binds.clear();
    PadFrame({});
    bridge_.BeginPadRebind("ToggleFreeCamera");
    PadFrame({GamepadButton::X});
    ASSERT_EQ(bridge_.GetPadBinding("ToggleFreeCamera"), "X");
    PadFrame({});
    bridge_.BeginPadRebind("Screenshot");
    PadFrame({GamepadButton::B});
    ASSERT_EQ(bridge_.GetPadBinding("Screenshot"), "B");
    PadFrame({});
    Key(GLFW_KEY_P);
    PadFrame({});
    PadFrame({GamepadButton::B});
    EXPECT_TRUE(app_.hud.freeCamera.TakeScreenshotRequest());
    EXPECT_TRUE(app_.hud.freeCamera.active());
    PadFrame({GamepadButton::X});
    EXPECT_FALSE(app_.hud.freeCamera.active());
}

TEST_F(PlayerChoicesTest, PauseCanMoveToAChordAndBackToStart) {
    const PadBinding confirm{GamepadButton::A, std::nullopt};
    EXPECT_FALSE(BindPadButton(config_, InputAction::Pause, confirm).empty());
    config_.user().pad_binds["Pause"] = "A";
    EXPECT_EQ(ResolvePadBindings(config_).Get(InputAction::Pause), GamepadButton::Start);
    config_.user().pad_binds.clear();
    const PadBinding stolen{GamepadButton::Start, GamepadButton::RightBumper};
    EXPECT_FALSE(BindPadButton(config_, InputAction::Interact, stolen).empty());
    PadFrame({});
    bridge_.BeginPadRebind("Pause");
    PadFrame({GamepadButton::RightBumper});
    PadFrame({GamepadButton::RightBumper, GamepadButton::X});
    ASSERT_EQ(bridge_.GetPadBinding("Pause"), "RB + X");
    PadFrame({});
    PadFrame({GamepadButton::Start});
    EXPECT_FALSE(app_.hud.paused);
    for (const bool paused : {true, false}) {
        PadFrame({GamepadButton::RightBumper});
        PadFrame({GamepadButton::RightBumper, GamepadButton::X});
        EXPECT_EQ(app_.hud.paused, paused);
        PadFrame({});
        EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
    }
    bridge_.BeginPadRebind("Pause");
    PadFrame({GamepadButton::Start});
    EXPECT_EQ(bridge_.GetPadBinding("Pause"), "Start");
    EXPECT_FALSE(app_.hud.paused);
    PadFrame({});
    PadFrame({GamepadButton::Start});
    EXPECT_TRUE(app_.hud.paused);
}

TEST_F(PlayerChoicesTest, MouseToolClickBetweenPollsCyclesOnce) {
    PadFrame({});
    bridge_.BeginRebind("NextTool");
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    PadFrame({});
    ASSERT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Seeds);
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Seeds);
}

TEST_F(PlayerChoicesTest, SwimmingBodyGetsVerticalIntentWithoutCycling) {
    EnterWater();
    PadFrame({GamepadButton::RightBumper});
    ASSERT_TRUE(player_->Dispatch(1, [](const auto& intent) {
        return intent.axes[static_cast<std::size_t>(body::BodyAxis::Vertical)] == body::kAxisMax &&
               intent.edges.empty();
    }));
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
}

TEST_F(PlayerChoicesTest, ResetWhileSwimmingFreesTheSpadeTrigger) {
    using Button = GamepadButton;
    using Client::Input::GamepadAxis;
    using Client::Input::PadTool;
    PadFrame({});
    PadFrame({Button::RightBumper});
    PadFrame({});
    PadFrame({Button::RightBumper});
    PadFrame({});
    ASSERT_EQ(pad_.Tool(), PadTool::Spade);
    bridge_.BeginPadRebind("NextTool");
    PadFrame({Button::RightBumper});
    PadFrame({Button::RightBumper, Button::X});
    PadFrame({});
    ASSERT_EQ(bridge_.GetPadBinding("NextTool"), "RB + X");

    EnterWater();
    ASSERT_TRUE(player_->Swimming());
    ASSERT_EQ(pad_.Tool(), PadTool::Spade);
    auto& trigger = raw_.state.axes[static_cast<std::size_t>(GamepadAxis::RightTrigger)];
    trigger = 1.0f;
    ASSERT_TRUE(PadFrame({}).pressed.test(At(InputAction::TerrainDig)));
    bridge_.ResetControls();
    EXPECT_EQ(pad_.Tool(), PadTool::Hands);
    EXPECT_TRUE(PadFrame({}).held.none());
    trigger = 0.0f;
    PadFrame({});
    EXPECT_TRUE(PadFrame({Button::RightBumper}).held.test(At(InputAction::NoclipUp)));
    PadFrame({});
    trigger = 1.0f;
    EXPECT_TRUE(PadFrame({}).pressed.test(At(InputAction::Use)));
}

TEST_F(PlayerChoicesTest, PauseCancelsPlantAndHearthTaps) {
    using Luminumbra::world::HearthAction;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    const PlantOffer ripe{.ripe = true};
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    hearth.hold = HearthAction::Light;
    PadFrame({});
    PadFrame({GamepadButton::DpadDown});
    const auto use = [&] {
        return player_->DeviceHeld(InputAction::Interact);
    };
    ASSERT_TRUE(use());
    ASSERT_FALSE(game->plantUse.Update(ripe, use(), 0.0));
    ASSERT_FALSE(game->hearthUse.Update(hearth, use(), false, 0.0));
    PadFrame({GamepadButton::DpadDown, GamepadButton::Start});
    ASSERT_TRUE(app_.hud.paused);
    PadFrame({GamepadButton::DpadDown});
    PadFrame({GamepadButton::DpadDown, GamepadButton::Start});
    ASSERT_FALSE(app_.hud.paused);
    PadFrame({GamepadButton::DpadDown});
    EXPECT_FALSE(use());
    EXPECT_FALSE(game->plantUse.Update(ripe, use(), 0.1));
    EXPECT_FALSE(game->hearthUse.Update(hearth, use(), false, 0.1));
    PadFrame({});
    PadFrame({GamepadButton::DpadDown});
    EXPECT_FALSE(game->plantUse.Update(ripe, use(), 0.2));
    EXPECT_FALSE(game->hearthUse.Update(hearth, use(), false, 0.2));
    PadFrame({});
    EXPECT_EQ(game->plantUse.Update(ripe, use(), 0.3), PlantVerb::Harvest);
    EXPECT_EQ(game->hearthUse.Update(hearth, use(), false, 0.3), HearthAction::Add);

    PadFrame({GamepadButton::DpadDown});
    ASSERT_TRUE(use());
    ASSERT_FALSE(game->plantUse.Update(ripe, use(), 0.4));
    ASSERT_FALSE(game->hearthUse.Update(hearth, use(), false, 0.4));
    Key(GLFW_KEY_W);
    raw_.state.connected = false;
    PadFrame({});
    EXPECT_FALSE(use());
    EXPECT_FALSE(game->plantUse.Update(ripe, use(), 0.5));
    EXPECT_FALSE(game->hearthUse.Update(hearth, use(), false, 0.5));
    app_.hud.game = nullptr;
}

TEST_F(PlayerChoicesTest, AChordTakingInteractCancelsPlantAndHearthTaps) {
    using Luminumbra::world::HearthAction;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    const PlantOffer ripe{.ripe = true};
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    hearth.hold = HearthAction::Light;
    const auto no_tap = [&](double seconds) {
        const bool use = player_->DeviceHeld(InputAction::Interact);
        EXPECT_FALSE(game->plantUse.Update(ripe, use, seconds));
        EXPECT_FALSE(game->hearthUse.Update(hearth, use, false, seconds));
    };
    PadFrame({});
    PadFrame({GamepadButton::DpadDown});
    ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
    no_tap(0.0);
    const auto late = PadFrame({GamepadButton::DpadDown, GamepadButton::LeftBumper});
    EXPECT_FALSE(late.held.test(At(InputAction::StanceTrimDown)));
    EXPECT_FALSE(player_->PadHeld(InputAction::Interact));
    no_tap(0.05);
    PadFrame({GamepadButton::DpadDown});
    no_tap(0.1);
    PadFrame({});
    no_tap(0.15);
    PadFrame({GamepadButton::DpadDown});
    no_tap(0.2);
    PadFrame({});
    const bool use = player_->DeviceHeld(InputAction::Interact);
    EXPECT_EQ(game->plantUse.Update(ripe, use, 0.25), PlantVerb::Harvest);
    EXPECT_EQ(game->hearthUse.Update(hearth, use, false, 0.25), HearthAction::Add);
    app_.hud.game = nullptr;
}

TEST_F(PlayerChoicesTest, EitherReleaseCanFinishAnInteractChord) {
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    config_.user().pad_binds["Interact"] = "RightBumper+X";
    pad_.SetBindings(ResolvePadBindings(config_));
    double now = 0.0;
    const auto use = [&] {
        const bool down = player_->DeviceHeld(InputAction::Interact);
        now += 0.05;
        return game->plantUse.Update({.ripe = true}, down, now);
    };
    PadFrame({});
    for (const auto remaining : {GamepadButton::X, GamepadButton::RightBumper}) {
        PadFrame({GamepadButton::RightBumper});
        PadFrame({GamepadButton::RightBumper, GamepadButton::X});
        ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
        EXPECT_FALSE(use());
        PadFrame({remaining});
        EXPECT_EQ(use(), PlantVerb::Harvest);
        PadFrame({});
        EXPECT_FALSE(use());
    }
    app_.hud.game = nullptr;
}

TEST_F(PlayerChoicesTest, MouseToolChangeCancelsHeldInteractChord) {
    using Button = GamepadButton;
    using Client::Input::GamepadAxis;
    using Luminumbra::world::HearthAction;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    const PadBinding chord{Button::RightTrigger, Button::RightBumper};
    ASSERT_EQ(BindPadButton(config_, InputAction::Interact, chord), "");
    ASSERT_EQ(BindMouseButton(config_, InputAction::NextTool, GLFW_MOUSE_BUTTON_4), "");
    pad_.SetBindings(ResolvePadBindings(config_));
    player_->ApplyKeyBindings(config_);
    const PlantOffer ripe{.ripe = true};
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    hearth.hold = HearthAction::Light;
    const auto no_tap = [&](double seconds) {
        const bool use = player_->DeviceHeld(InputAction::Interact);
        EXPECT_FALSE(game->plantUse.Update(ripe, use, seconds));
        EXPECT_FALSE(game->hearthUse.Update(hearth, use, false, seconds));
    };

    auto& trigger = raw_.state.axes[static_cast<std::size_t>(GamepadAxis::RightTrigger)];
    PadFrame({});
    PadFrame({Button::RightBumper});
    trigger = 1.0f;
    PadFrame({Button::RightBumper});
    ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
    no_tap(0.0);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    PadFrame({Button::RightBumper});
    ASSERT_EQ(pad_.Tool(), Client::Input::PadTool::Seeds);
    ASSERT_TRUE(pad_.NavigationHeld().test(static_cast<std::size_t>(Button::RightTrigger)));
    ASSERT_TRUE(pad_.NavigationHeld().test(static_cast<std::size_t>(Button::RightBumper)));
    ASSERT_FALSE(player_->PadHeld(InputAction::Interact));
    no_tap(0.05);
    trigger = 0.0f;
    PadFrame({Button::RightBumper});
    no_tap(0.1);
    trigger = 1.0f;
    PadFrame({Button::RightBumper});
    ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
    no_tap(0.15);
    trigger = 0.0f;
    PadFrame({Button::RightBumper});
    const bool use = player_->DeviceHeld(InputAction::Interact);
    ASSERT_FALSE(use);
    EXPECT_EQ(game->plantUse.Update(ripe, use, 0.2), PlantVerb::Harvest);
    EXPECT_EQ(game->hearthUse.Update(hearth, use, false, 0.2), HearthAction::Add);
    app_.hud.game = nullptr;
}

TEST_F(PlayerChoicesTest, SharedPlantKeyDoesNotBlockSeedsTrigger) {
    config_.user().keybinds["FarmPlant"] = GLFW_KEY_F;
    player_->ApplyKeyBindings(config_);
    const bool shared = player_->key(InputAction::Interact) == player_->key(InputAction::FarmPlant);
    ASSERT_TRUE(shared);
    PadFrame({});
    PadFrame({GamepadButton::RightBumper});
    PadFrame({});
    raw_.state.axes[static_cast<std::size_t>(Client::Input::GamepadAxis::RightTrigger)] = 1.0f;
    PadFrame({});
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    game->usePrompt = PlantPrompt({.ripe = true}, "F", 0.0f);
    const PlayerVerbs verbs{app_, window_, router_, *player_, *camera_, nullptr, *session};
    EXPECT_TRUE(verbs.PlantPressed());
    EXPECT_FALSE(verbs.PlantPressed());
    app_.hud.game = nullptr;
    auto& edges = app_.interactions;
    EXPECT_FALSE(edges.PlantPressed(true, shared, false));
    EXPECT_FALSE(edges.PlantPressed(true, false, false)) << "a prompt disappearing is no press";
    EXPECT_TRUE(edges.PlantPressed(true, shared, true));
}

TEST_F(PlayerChoicesTest, HintsFollowBindingsLastDeviceAndDisconnect) {
    config_.user().keybinds["FarmPlant"] = GLFW_KEY_LEFT_SHIFT;
    config_.user().pad_binds["Interact"] = "RightBumper+X";
    player_->ApplyKeyBindings(config_);
    pad_.SetBindings(ResolvePadBindings(config_));
    PadFrame({});
    PadFrame({GamepadButton::RightBumper});
    PadFrame({});
    const auto seeds = FarmHint(app_.hud, *player_);
    EXPECT_NE(seeds.find("RT</strong> plant"), std::string::npos);
    EXPECT_NE(seeds.find("RB + X</strong> tend"), std::string::npos);
    EXPECT_EQ(seeds.find("harvest"), std::string::npos);
    PadFrame({GamepadButton::RightBumper});
    PadFrame({});
    ASSERT_EQ(pad_.Tool(), Client::Input::PadTool::Spade);
    EXPECT_TRUE(PadPrompts(app_.hud));
    Key(GLFW_KEY_W);
    EXPECT_FALSE(PadPrompts(app_.hud));
    const auto keyboard = FarmHint(app_.hud, *player_);
    EXPECT_NE(keyboard.find("Shift</strong> plant"), std::string::npos);
    EXPECT_EQ(keyboard.find("RT</strong>"), std::string::npos);
    PadFrame({GamepadButton::A});
    EXPECT_TRUE(PadPrompts(app_.hud));
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    game->padToolShown = pad_.Tool();
    game->padToolShownUntil = 10.0;
    raw_.state.connected = false;
    PadFrame({});
    EXPECT_FALSE(app_.hud.padLast);
    EXPECT_FALSE(PadPrompts(app_.hud));
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
    EXPECT_EQ(game->padToolShown, Client::Input::PadTool::Hands);
    EXPECT_EQ(game->padToolShownUntil, 0.0);
    EXPECT_EQ(FarmHint(app_.hud, *player_), keyboard);
    app_.hud.game = nullptr;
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
        const auto binding = PadBindingOf(defaults, def.action);
        if (!binding) {
            continue;
        }
        for (const auto& other : Client::kInputActionDefs) {
            const auto second = PadBindingOf(defaults, other.action);
            if (other.action > def.action && second) {
                EXPECT_TRUE(Client::MaySharePadButton(def.action, *binding, other.action, *second))
                    << def.name << " and " << other.name;
            }
        }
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

TEST(PlayerChoicesRules, AnUnsafeSavedBumperDoesNotDisplaceCyclingOrUnrelatedSwaps) {
    SystemConfig config;
    config.user().pad_binds["Jump"] = "RightBumper";
    config.user().pad_binds["ToggleFreeCamera"] = "DpadUp";
    config.user().pad_binds["Pack"] = "Y";
    config.user().pad_binds["Grab"] = "Back";
    const auto pad = ResolvePadBindings(config);
    EXPECT_EQ(pad.Get(InputAction::Jump), GamepadButton::A);
    EXPECT_EQ(pad.Get(InputAction::ToggleFreeCamera), GamepadButton::DpadUp);
    const auto next = PadBindingOf(pad, InputAction::NextTool);
    ASSERT_TRUE(next);
    EXPECT_FALSE(next->modifier);
    EXPECT_EQ(next->button, GamepadButton::RightBumper);
    EXPECT_EQ(pad.Get(InputAction::InteractOther), GamepadButton::DpadUp);
    EXPECT_EQ(pad.Get(InputAction::PutAway), GamepadButton::Y) << "it follows the pack";
    EXPECT_EQ(pad.Get(InputAction::Grab), GamepadButton::Back);
    const auto warning = DescribeButtonConflicts(config);
    EXPECT_NE(warning.find("jump"), std::string::npos);
    EXPECT_EQ(warning.find("next tool"), std::string::npos);
}

TEST(PlayerChoicesRules, AToolActionCanShareAHandButton) {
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
