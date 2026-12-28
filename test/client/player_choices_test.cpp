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
#include "input/PlayerKeyScopes.h"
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

        console_.Initialize({});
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

TEST_F(PlayerChoicesTest, MenuNavigationIsReservedDuringCaptureAndLoad) {
    using Button = GamepadButton;
    config_.user().keybinds = {{"Screenshot", GLFW_KEY_F9},
                               {"FarmFertilize", GLFW_KEY_F8},
                               {"LeanRight", GLFW_KEY_F7},
                               {"BankRight", GLFW_KEY_F6},
                               {"Jump", GLFW_KEY_F5},
                               {"NoclipUp", GLFW_KEY_F4}};
    const auto good = config_.user().keybinds;
    for (const auto action : {InputAction::Pause, InputAction::Pack}) {
        const auto& def = Client::kInputActionDefs[At(action)];
        for (const int key : {GLFW_KEY_ENTER,
                              GLFW_KEY_KP_ENTER,
                              GLFW_KEY_TAB,
                              GLFW_KEY_SPACE,
                              GLFW_KEY_UP,
                              GLFW_KEY_DOWN,
                              GLFW_KEY_LEFT,
                              GLFW_KEY_RIGHT,
                              GLFW_KEY_H,
                              GLFW_KEY_E,
                              GLFW_KEY_X}) {
            if (action == InputAction::Pause &&
                (key == GLFW_KEY_H || key == GLFW_KEY_E || key == GLFW_KEY_X))
                continue;
            SCOPED_TRACE(key);
            bridge_.BeginRebind(def.name);
            Key(key);
            EXPECT_LT(app_.hud.rebindCaptureAction, 0);
            EXPECT_FALSE(app_.hud.rebindStatus.empty());
            EXPECT_EQ(config_.user().keybinds, good);
            config_.user().keybinds[def.name] = key;
            EXPECT_EQ(Client::ResolvePlayerKeys(config_)[At(action)], def.default_key);
            Client::LoadKeyboardAndMouseBindings(config_, app_.hud.rebindStatus);
            EXPECT_EQ(config_.user().keybinds, good);
        }
    }
    for (const auto button : {Button::A,
                              Button::RightBumper,
                              Button::DpadUp,
                              Button::DpadDown,
                              Button::DpadLeft,
                              Button::DpadRight}) {
        const PadBinding plain{button, std::nullopt};
        SCOPED_TRACE(PadBindingText(plain));
        // Free the navigation buttons, including chords with those primaries.
        auto& saved = config_.user().pad_binds;
        saved = {{"Jump", ""},
                 {"PaceUp", ""},
                 {"PaceDown", ""},
                 {"Interact", ""},
                 {"InteractOther", ""},
                 {"NoclipUp", ""},
                 {"FarmWater", ""},
                 {"FarmFertilize", ""},
                 {"Guard", ""},
                 {"NextTool", "LeftBumper+LeftStick"},
                 {"Traverse", ""},
                 {"StanceTrimUp", ""},
                 {"StanceTrimDown", ""},
                 {"BankLeft", ""},
                 {"BankRight", ""}};
        EXPECT_FALSE(BindPadButton(config_, InputAction::Pause, plain).empty());
        saved["Pause"] = PadBindingText(plain);
        EXPECT_EQ(LoadPadBindings(config_).Get(InputAction::Pause), Button::Start);
        EXPECT_FALSE(saved.contains("Pause"));
    }
}

TEST_F(PlayerChoicesTest, DamagedBindingsAreRepairedBeforeEditingAndSwapsSurvive) {
    config_.OverlayUserFromJsonString(R"({
        "user": {
            "controls": {
                "MoveForward": -1, "Interact": 256, "Pack": 500, "MoveBack": 0,
                "Jump": 10, "Crouch": 350, "LeanLeft": 4294967352,
                "MoveLeft": 68, "MoveRight": 65, "Pause": 87, "Aim": 280,
                "Reload": 280, "FarmPlant": 340, "FarmWater": 270, "NextTool": 300,
                "Future": 432
            },
            "mouse_binds": {
                "Use": 1, "Aim": 0, "Melee": -1, "Interact": 4294967296,
                "Jump": 4, "Crouch": 4, "Sprint": 1, "Pack": 8, "Future": 9
            },
            "pad_binds": {"Pause": "A", "Interact": "RightBumper+X"}
        }
    })");
    const auto keys = Client::ResolvePlayerKeys(config_);
    const auto mouse = Client::ResolveMouseButtons(config_);
    EXPECT_FALSE(config_.user().keybinds.contains("LeanLeft"));
    EXPECT_FALSE(config_.user().mouse_binds.contains("Interact"));
    for (const auto action : {InputAction::MoveForward,
                              InputAction::MoveBack,
                              InputAction::Jump,
                              InputAction::Crouch,
                              InputAction::Interact,
                              InputAction::Pack,
                              InputAction::LeanLeft,
                              InputAction::Pause,
                              InputAction::Reload,
                              InputAction::FarmPlant,
                              InputAction::FarmWater,
                              InputAction::NextTool}) {
        const auto& def = Client::kInputActionDefs[At(action)];
        EXPECT_EQ(keys[At(action)], def.default_key) << def.name;
    }
    EXPECT_EQ(keys[At(InputAction::MoveLeft)], GLFW_KEY_D);
    EXPECT_EQ(keys[At(InputAction::MoveRight)], GLFW_KEY_A);
    EXPECT_EQ(keys[At(InputAction::Aim)], GLFW_KEY_CAPS_LOCK);
    EXPECT_EQ(mouse[At(InputAction::Use)], GLFW_MOUSE_BUTTON_RIGHT);
    EXPECT_EQ(mouse[At(InputAction::Aim)], GLFW_MOUSE_BUTTON_LEFT);
    EXPECT_EQ(mouse[At(InputAction::Jump)], 4);
    for (const auto action : {InputAction::Crouch,
                              InputAction::Sprint,
                              InputAction::Pack,
                              InputAction::Interact,
                              InputAction::Melee})
        EXPECT_EQ(mouse[At(action)], Client::kNoMouseButton);
    WireChoices();
    const auto status = bridge_.GetKeybindStatus();
    EXPECT_NE(status.find("Keyboard move forward"), std::string::npos);
    EXPECT_NE(status.find("Mouse crouch"), std::string::npos);
    EXPECT_NE(status.find("Controller pause"), std::string::npos);
    EXPECT_EQ(bridge_.GetPadBinding("Interact"), "RB + X");
    EXPECT_EQ(config_.user().keybinds.size(), 4u);
    EXPECT_EQ(config_.user().keybinds.at("Future"), 432);
    EXPECT_EQ(config_.user().mouse_binds.size(), 5u);
    EXPECT_EQ(config_.user().mouse_binds.at("Future"), 9);
    EXPECT_EQ(Client::ResolvePlayerKeys(config_), keys);
    EXPECT_EQ(Client::ResolveMouseButtons(config_), mouse);
    bridge_.BeginRebind("Aim");
    Key(GLFW_KEY_F12);
    EXPECT_EQ(player_->key(InputAction::Aim), GLFW_KEY_F12);
    EXPECT_EQ(player_->key(InputAction::Reload), GLFW_KEY_4);
    EXPECT_EQ(BindMouseButton(config_, InputAction::Jump, Client::kNoMouseButton), "");
    EXPECT_EQ(Client::ResolveMouseButtons(config_)[At(InputAction::Crouch)],
              Client::kNoMouseButton);
}

TEST_F(PlayerChoicesTest, FullscreenIsReservedButNextToolKeepsF12) {
    config_.OverlayUserFromJsonString(R"({"user":{"controls":{"NextTool":300}}})");
    WireChoices();
    EXPECT_EQ(Client::ResolvePlayerKeys(config_)[At(InputAction::NextTool)], GLFW_KEY_UNKNOWN);
    EXPECT_TRUE(config_.user().keybinds.empty());
    config_.OverlayUserFromJsonString(R"({"user":{"controls":{"NextTool":301}}})");
    WireChoices();
    EXPECT_EQ(Client::ResolvePlayerKeys(config_)[At(InputAction::NextTool)], GLFW_KEY_F12);
    ASSERT_EQ(config_.user().keybinds.size(), 1u);
    EXPECT_EQ(config_.user().keybinds.at("NextTool"), GLFW_KEY_F12);
}

TEST_F(PlayerChoicesTest, BindingStatusKeepsKeyboardAndMouseWarningsAlongsideRepairs) {
    Client::SettingsBridge settings;
    settings.GetKeybindStatus = [&] {
        return Client::DescribeBindingConflicts(
            [&](const auto& def) { return config_.keybind(def.name, def.default_key); });
    };
    config_.user().pad_binds["Pause"] = "A";
    WirePlayerChoices(settings,
                      {.app = app_,
                       .config = config_,
                       .pad = pad_,
                       .apply = {},
                       .set_color_vision = {},
                       .set_language = {}});
    config_.user().keybinds["Jump"] = GLFW_KEY_W;
    config_.user().mouse_binds["Sprint"] = GLFW_MOUSE_BUTTON_RIGHT;
    const auto status = settings.GetKeybindStatus();
    EXPECT_NE(status.find("Controller pause"), std::string::npos);
    EXPECT_NE(status.find("move forward and jump"), std::string::npos);
    EXPECT_NE(status.find("sprint and aim"), std::string::npos);
}

TEST_F(PlayerChoicesTest, ShutterCannotTakeAscentButCanShareASeparateJumpKey) {
    EXPECT_EQ(PlayerKeyScopes(Client::kInputActionDefs[At(InputAction::Jump)]),
              static_cast<unsigned>(Client::Debug::Gameplay));
    EXPECT_EQ(PlayerKeyScopes(Client::kInputActionDefs[At(InputAction::Screenshot)]),
              static_cast<unsigned>(Client::Debug::FreeCamera));
    EXPECT_EQ(PlayerKeyScopes(Client::kInputActionDefs[At(InputAction::NoclipUp)]),
              static_cast<unsigned>(Client::Debug::Gameplay) |
                  static_cast<unsigned>(Client::Debug::FreeCamera));
    EXPECT_EQ(PlayerKeyScopes(Client::kInputActionDefs[At(InputAction::ToggleNoclip)]), 0u);

    bridge_.BeginRebind("Screenshot");
    Key(GLFW_KEY_SPACE);
    EXPECT_NE(app_.hud.rebindStatus.find("swim or fly up"), std::string::npos);
    EXPECT_FALSE(config_.user().keybinds.contains("Screenshot"));
    config_.user().keybinds["Screenshot"] = GLFW_KEY_SPACE;
    WireChoices();
    EXPECT_FALSE(config_.user().keybinds.contains("Screenshot"));
    EXPECT_EQ(Client::ResolvePlayerKeys(config_)[At(InputAction::Screenshot)], GLFW_KEY_ENTER);

    // Live developer bindings reserve F8 (client.settings) across gameplay and free camera.
    bridge_.BeginRebind("NoclipUp");
    Key(GLFW_KEY_F8);
    EXPECT_NE(app_.hud.rebindStatus.find("developer shortcut"), std::string::npos);
    EXPECT_EQ(player_->key(InputAction::NoclipUp), GLFW_KEY_SPACE);
    EXPECT_FALSE(config_.user().keybinds.contains("NoclipUp"));

    bridge_.BeginRebind("Screenshot");
    Key(GLFW_KEY_F8);
    EXPECT_NE(app_.hud.rebindStatus.find("developer shortcut"), std::string::npos);
    EXPECT_EQ(player_->key(InputAction::Screenshot), GLFW_KEY_ENTER);

    // Scope-specific developer bindings block only overlapping scopes.
    bridge_.BeginRebind("Screenshot");
    Key(GLFW_KEY_BACKSLASH);
    EXPECT_NE(app_.hud.rebindStatus.find("developer shortcut"), std::string::npos);
    EXPECT_EQ(player_->key(InputAction::Screenshot), GLFW_KEY_ENTER);
    bridge_.BeginRebind("NoclipUp");
    Key(GLFW_KEY_LEFT_BRACKET);
    EXPECT_NE(app_.hud.rebindStatus.find("developer shortcut"), std::string::npos);
    EXPECT_EQ(player_->key(InputAction::NoclipUp), GLFW_KEY_SPACE);
    bridge_.BeginRebind("Screenshot");
    Key(GLFW_KEY_LEFT_BRACKET);
    EXPECT_TRUE(app_.hud.rebindStatus.empty());
    EXPECT_EQ(player_->key(InputAction::Screenshot), GLFW_KEY_LEFT_BRACKET);

    bridge_.BeginRebind("NoclipUp");
    Key(GLFW_KEY_F12);
    EXPECT_TRUE(app_.hud.rebindStatus.empty());
    bridge_.BeginRebind("Screenshot");
    Key(GLFW_KEY_SPACE);
    EXPECT_TRUE(app_.hud.rebindStatus.empty());
    EXPECT_EQ(player_->key(InputAction::NoclipUp), GLFW_KEY_F12);
    EXPECT_EQ(player_->key(InputAction::Screenshot), player_->key(InputAction::Jump));
    bridge_.BeginRebind("NoclipUp");
    Key(GLFW_KEY_SPACE);
    EXPECT_NE(app_.hud.rebindStatus.find("screenshot"), std::string::npos);
    EXPECT_EQ(player_->key(InputAction::NoclipUp), GLFW_KEY_F12);
}

TEST(PlayerChoicesRules, EveryKeyPairAgreesAcrossCaptureLoadingAndSettings) {
    using Action = InputAction;
    // Enumerate the actual camera controls independently of the binding registry.
    constexpr std::array camera = {Action::MoveForward,
                                   Action::MoveBack,
                                   Action::MoveLeft,
                                   Action::MoveRight,
                                   Action::Sprint,
                                   Action::NoclipUp,
                                   Action::NoclipDown,
                                   Action::ToggleFreeCamera,
                                   Action::Screenshot};
    const auto shares_motion = [](Action a, Action b) {
        if (a == Action::Jump)
            return b == Action::NoclipUp || b == Action::NoclipDown;
        return a == Action::Crouch && b == Action::NoclipDown;
    };
    const auto shares = [&](Action a, Action b) {
        if (a == Action::Screenshot)
            return std::ranges::find(camera, b) == camera.end();
        return shares_motion(a, b) || (a == Action::FarmPlant && b == Action::Interact);
    };
    SystemConfig config;
    for (const auto& left : Client::kInputActionDefs) {
        const auto a = left.action;
        ASSERT_EQ(&left, &Client::kInputActionDefs[At(a)]);
        ASSERT_EQ(Client::ListedInSettings(a), a != Action::ToggleNoclip) << left.name;
        if (!Client::ListedInSettings(a))
            continue;
        for (const auto& right : Client::kInputActionDefs) {
            const auto b = right.action;
            if (a >= b || !Client::ListedInSettings(b))
                continue;
            SCOPED_TRACE(std::string(left.name) + " / " + right.name);
            const bool allowed = shares(a, b) || shares(b, a);
            const auto key_of = [&](const Client::InputActionDef& def) {
                return def.action == a || def.action == b ? GLFW_KEY_F12 : def.default_key;
            };
            EXPECT_EQ(Client::FindBindingConflict(a, GLFW_KEY_F12, key_of),
                      allowed ? nullptr : &right);
            EXPECT_EQ(Client::FindBindingConflict(b, GLFW_KEY_F12, key_of),
                      allowed ? nullptr : &left);
            EXPECT_EQ(Client::DescribeBindingConflicts(key_of).empty(), allowed);
            config.user().keybinds = {{left.name, GLFW_KEY_F12}, {right.name, GLFW_KEY_F12}};
            std::string report;
            Client::LoadKeyboardAndMouseBindings(config, report);
            EXPECT_EQ(report.empty(), allowed);
            EXPECT_EQ(config.user().keybinds.size(), allowed ? 2u : 1u);
            const auto keys = Client::ResolvePlayerKeys(config);
            EXPECT_EQ(keys[At(a)], GLFW_KEY_F12);
            EXPECT_EQ(keys[At(b)], allowed ? GLFW_KEY_F12 : right.default_key);
            if (Client::AcceptsMouseButton(a) && Client::AcceptsMouseButton(b)) {
                const bool mouse_alias = shares_motion(a, b) || shares_motion(b, a);
                EXPECT_EQ(Client::MayShareButton(a, b), mouse_alias);
                EXPECT_EQ(Client::MayShareButton(b, a), mouse_alias);
            }
        }
    }
}

TEST(PlayerChoicesRules, RestoringADefaultRechecksEarlierOverrides) {
    SystemConfig config;
    config.user().keybinds = {{"MoveForward", GLFW_KEY_S}, {"MoveBack", GLFW_KEY_A}};
    config.user().mouse_binds = {{"Use", GLFW_MOUSE_BUTTON_RIGHT},
                                 {"Aim", GLFW_MOUSE_BUTTON_MIDDLE}};
    std::string report;
    Client::LoadKeyboardAndMouseBindings(config, report);
    EXPECT_TRUE(config.user().keybinds.empty());
    EXPECT_TRUE(config.user().mouse_binds.empty());
    EXPECT_EQ(Client::ResolvePlayerKeys(config), Client::BodyCapture::DefaultKeys());
    EXPECT_EQ(Client::ResolveMouseButtons(config), Client::DefaultMouseButtons());
    EXPECT_FALSE(report.empty());
}

TEST_F(PlayerChoicesTest, NonPrintingKeysHaveReadableLabels) {
    for (int key = GLFW_KEY_F1; key <= GLFW_KEY_F25; ++key)
        EXPECT_EQ(KeyDisplayLabel(key), "F" + std::to_string(key - GLFW_KEY_F1 + 1));
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_LEFT), "Left");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_UP), "Up");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_BACKSPACE), "Backspace");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_INSERT), "Insert");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_DELETE), "Delete");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_PAGE_UP), "Page Up");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_PAGE_DOWN), "Page Down");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_HOME), "Home");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_END), "End");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_KP_ENTER), "Keypad Enter");
    EXPECT_EQ(KeyDisplayLabel(GLFW_KEY_KP_3), "Keypad 3");
    bridge_.BeginRebind("Interact");
    Key(GLFW_KEY_F12);
    EXPECT_EQ(ActionPrompt(app_.hud, *player_, InputAction::Interact), "F12");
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

TEST_F(PlayerChoicesTest, SimultaneousBumperAndBackCaptureTheWholePackChord) {
    using Button = GamepadButton;
    PadFrame({});
    bridge_.BeginPadRebind("Pack");
    PadFrame({Button::RightBumper, Button::Back});
    EXPECT_LT(app_.hud.rebindCaptureAction, 0);
    PadFrame({});
    const PadBinding chord{Button::Back, Button::RightBumper};
    EXPECT_EQ(PadBindingOf(pad_.Bindings(), InputAction::Pack), chord);
    EXPECT_EQ(PadBindingOf(ResolvePadBindings(config_), InputAction::Pack), chord);
    EXPECT_EQ(bridge_.GetPadBinding("PutAway"), "RB + Back");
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

TEST_F(PlayerChoicesTest, ControllerCanCancelClearAndStillBindBack) {
    using Button = GamepadButton;
    PadFrame({});
    SetGamePaused(window_, true);
    bridge_.BeginPadRebind("Crouch");
    PadFrame({Button::Back});
    ASSERT_TRUE(app_.hud.rebindCapturePad);
    PadFrame({Button::Back, Button::B});
    EXPECT_LT(app_.hud.rebindCaptureAction, 0);
    EXPECT_FALSE(app_.hud.rebindCapturePad);
    EXPECT_TRUE(config_.user().pad_binds.empty());
    EXPECT_TRUE(app_.hud.rebindStatus.empty());
    EXPECT_TRUE(app_.hud.paused);
    PadFrame({});
    bridge_.BeginPadRebind("Crouch");
    PadFrame({Button::Back, Button::X});
    EXPECT_FALSE(pad_.Bindings().Get(InputAction::Crouch));
    EXPECT_EQ(config_.user().pad_binds.at("Crouch"), "");
    PadFrame({});
    bridge_.BeginPadRebind("Pause");
    PadFrame({Button::Back, Button::X});
    EXPECT_EQ(pad_.Bindings().Get(InputAction::Pause), Button::Start);
    EXPECT_FALSE(app_.hud.rebindStatus.empty());
    PadFrame({});
    bridge_.BeginPadRebind("Pack");
    PadFrame({Button::Back});
    PadFrame({});
    EXPECT_EQ(config_.user().pad_binds.at("Pack"), "Back");
    PadFrame({Button::B});
    EXPECT_FALSE(app_.hud.paused);
}

TEST_F(PlayerChoicesTest, LosingFocusForgetsPendingButtonsWithoutBindingThem) {
    PadFrame({});
    for (const auto first :
         {GamepadButton::LeftBumper, GamepadButton::RightBumper, GamepadButton::Back}) {
        bridge_.BeginPadRebind("Screenshot");
        PadFrame({first});
        ASSERT_EQ(app_.hud.rebindPadModifier, static_cast<int>(first));
        window_focus_callback(window_, GLFW_FALSE);
        PadFrame({});
        window_focus_callback(window_, GLFW_TRUE);
        PadFrame({});
        EXPECT_TRUE(app_.hud.rebindCapturePad);
        EXPECT_GE(app_.hud.rebindCaptureAction, 0);
        EXPECT_EQ(app_.hud.rebindPadModifier, -1);
        EXPECT_TRUE(config_.user().pad_binds.empty());
        Key(GLFW_KEY_ESCAPE);
        EXPECT_LT(app_.hud.rebindCaptureAction, 0);
        EXPECT_FALSE(app_.hud.rebindCapturePad);
    }
}

TEST_F(PlayerChoicesTest, WorldAndPauseTransitionsDisarmCaptures) {
    GameStateManager states;
    SetGameState(window_, states, GameState::IN_GAME);
    SetGamePaused(window_, true);
    PadFrame({});
    bridge_.BeginPadRebind("Screenshot");
    PadFrame({GamepadButton::RightBumper});
    ASSERT_GE(app_.hud.rebindPadModifier, 0);
    SetGamePaused(window_, false);
    EXPECT_FALSE(app_.hud.rebindCapturePad);
    EXPECT_EQ(app_.hud.rebindPadModifier, -1);
    EXPECT_EQ(app_.hud.rebindCaptureAction, -1);
    EXPECT_TRUE(router_.GameplayAllowed());
    bridge_.BeginRebind("Jump");
    RefreshInputOwnership(window_);
    ASSERT_EQ(router_.NavigationOwner(), InputOwner::Unfocused);
    SetGameState(window_, states, GameState::MAIN_MENU);
    EXPECT_EQ(router_.NavigationOwner(), InputOwner::RmlUi);
    EXPECT_EQ(app_.hud.rebindCaptureAction, -1);
    Key(GLFW_KEY_F12);
    EXPECT_TRUE(config_.user().keybinds.empty());
    EXPECT_TRUE(config_.user().pad_binds.empty());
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

TEST_F(PlayerChoicesTest, CrouchStepsStanceOnEveryPressWithoutAHoldSetting) {
    const auto* spec = Client::BodyVerbSpec(InputAction::Crouch);
    ASSERT_NE(spec, nullptr);
    EXPECT_EQ(spec->verb, body::verbs::kStanceStep);
    EXPECT_FALSE(spec->hold);
    EXPECT_FALSE(Client::BodyToggleable(InputAction::Crouch));
    EXPECT_FALSE(bridge_.fields.contains(ToggleFieldId("Crouch")));
    Client::BodyBindingConfig local;
    local.toggle.set(At(InputAction::Crouch));
    Client::BodyCapture capture(local);
    for (int press = 0; press < 2; ++press) {
        capture.OnKey(GLFW_KEY_LEFT_CONTROL, GLFW_PRESS);
        capture.OnKey(GLFW_KEY_LEFT_CONTROL, GLFW_RELEASE);
        const auto intent = capture.Seal({});
        ASSERT_EQ(intent.edges.size(), 1u);
        EXPECT_EQ(intent.edges.front().verb, body::verbs::kStanceStep);
        EXPECT_EQ(intent.edges.front().direction, body::EdgeDirection::Down);
    }
}

TEST_F(PlayerChoicesTest, FieldsSaveAndApplyAtOnce) {
    bridge_.fields.at("setting_invert_look").write("setting_invert_look", true);
    EXPECT_TRUE(config_.user().invert_look);
    bridge_.fields.at("setting_color_vision")
        .write("setting_color_vision", std::string("tritanopia"));
    EXPECT_EQ(config_.user().color_vision, "tritanopia");
    EXPECT_EQ(vision_, "tritanopia");
    bridge_.fields.at("setting_death_cost").write("setting_death_cost", std::string("keep"));
    EXPECT_EQ(config_.user().death_cost, "keep");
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
    if (!chord || !chord->modifier)
        FAIL() << "Expected the saved NextTool chord with a modifier";
    const auto modifier = *chord->modifier;
    const auto button = chord->button;
    EXPECT_EQ(bridge_.GetPadBinding("NextTool"), PadBindingLabel(chord));
    EXPECT_TRUE(bridge_.GetKeybindStatus().empty());
    PadFrame({});
    EXPECT_TRUE(PadFrame({GamepadButton::A}).pressed.test(At(InputAction::Jump)));
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), Client::Input::PadTool::Hands);
    for (const auto action : {InputAction::FarmPlant, InputAction::TerrainDig}) {
        PadFrame({modifier});
        EXPECT_FALSE(PadFrame({modifier, button}).pressed.any());
        if (action == InputAction::FarmPlant) {
            EXPECT_FALSE(PadFrame({button}).held.any());
            EXPECT_TRUE(PadFrame({}).pressed.test(At(InputAction::NextTool)));
        } else {
            EXPECT_TRUE(PadFrame({modifier}).pressed.test(At(InputAction::NextTool)));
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

TEST_F(PlayerChoicesTest, PauseChordsCannotStealCameraExitOrScreenshot) {
    using Button = GamepadButton;
    PadFrame({});
    for (const auto primary : {Button::A, Button::B}) {
        const PadBinding chord{primary, Button::RightBumper};
        ASSERT_TRUE(BindPadButton(config_, InputAction::Pause, chord).empty());
        pad_.SetBindings(ResolvePadBindings(config_));
        Key(GLFW_KEY_P);
        ASSERT_TRUE(app_.hud.freeCamera.active());
        PadFrame({});
        PadFrame({Button::RightBumper});
        PadFrame({Button::RightBumper, primary});
        EXPECT_FALSE(pad_.MenuPressed());
        EXPECT_EQ(app_.hud.freeCamera.TakeScreenshotRequest(), primary == Button::A);
        EXPECT_EQ(app_.hud.freeCamera.active(), primary == Button::A);
        if (app_.hud.freeCamera.active())
            Key(GLFW_KEY_ESCAPE);
        PadFrame({});
    }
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

TEST_F(PlayerChoicesTest, ANewWorldAndAReconnectedPadStartWithHands) {
    using Client::Input::PadTool;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    PadFrame({});
    PadFrame({GamepadButton::RightBumper});
    PadFrame({});
    ASSERT_EQ(pad_.Tool(), PadTool::Seeds);
    game->padToolShown = pad_.Tool();
    game->padToolShownUntil = 100.0;
    ResetPlayerInput(bindings_, pad_);
    EXPECT_EQ(pad_.Tool(), PadTool::Hands);
    EXPECT_EQ(game->padToolShown, PadTool::Hands);
    EXPECT_EQ(game->padToolShownUntil, 0.0);
    app_.hud.game = nullptr;
    ASSERT_TRUE(BindMouseButton(config_, InputAction::NextTool, GLFW_MOUSE_BUTTON_4).empty());
    player_->ApplyKeyBindings(config_);
    raw_.state.connected = false;
    PadFrame({});
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    PadFrame({});
    raw_.state.connected = true;
    PadFrame({});
    EXPECT_EQ(pad_.Tool(), PadTool::Hands);
}

TEST_F(PlayerChoicesTest, PackUsesCurrentReachOnTheFirstPressAfterAMenu) {
    bool possible = false;
    int samples = 0;
    bindings_.canPutAway = [&] {
        ++samples;
        return possible;
    };
    const auto poll = [&](bool down, double seconds) {
        raw_.state.buttons.set(static_cast<std::size_t>(GamepadButton::Back), down);
        return PollGamepad(window_, pad_, Client::Input::MakeGamepadGate(router_), seconds);
    };
    raw_.state.connected = false;
    poll(false, 0.0);
    raw_.state.connected = true;
    poll(false, 0.05);
    SetGamePaused(window_, true);
    poll(false, 0.1);
    EXPECT_EQ(samples, 0);
    SetGamePaused(window_, false);
    poll(false, 0.2);
    EXPECT_EQ(samples, 0);
    possible = true;
    EXPECT_TRUE(poll(true, 0.3).pressed.none());
    EXPECT_EQ(samples, 1);
    const auto hold = poll(true, 0.9);
    EXPECT_TRUE(hold.pressed.test(At(InputAction::PutAway)));
    EXPECT_FALSE(hold.pressed.test(At(InputAction::Pack)));
    poll(false, 1.0);
    EXPECT_EQ(samples, 1);
    possible = false;
    EXPECT_TRUE(poll(true, 1.1).pressed.test(At(InputAction::Pack)));
    EXPECT_EQ(samples, 2);
    poll(false, 1.2);
    possible = true;
    EXPECT_TRUE(poll(true, 1.3).pressed.none());
    EXPECT_TRUE(poll(false, 1.4).pressed.test(At(InputAction::Pack)));
    EXPECT_EQ(samples, 3);

    config_.user().pad_binds["PutAway"] = "RightBumper+X";
    pad_.SetBindings(ResolvePadBindings(config_));
    EXPECT_TRUE(poll(true, 1.5).pressed.test(At(InputAction::Pack)));
    EXPECT_EQ(samples, 3);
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

TEST_F(PlayerChoicesTest, CancellingInteractPreservesFreshAndHeldSecondaryEdges) {
    using Button = GamepadButton;
    using Luminumbra::world::HearthAction;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    const PlayerVerbs verbs{app_, window_, router_, *player_, *camera_, nullptr, *session};
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    hearth.hold = HearthAction::Light;
    hearth.other = HearthAction::Take;
    const auto update = [&](double now) {
        return game->hearthUse.Update(
            hearth, verbs.Down(InputAction::Interact), verbs.Down(InputAction::InteractOther), now);
    };
    PadFrame({});
    for (const bool continuing : {false, true}) {
        if (continuing) {
            key_callback(window_, GLFW_KEY_L, 0, GLFW_PRESS, 0);
            ASSERT_EQ(update(0.0), HearthAction::Take);
        }
        PadFrame({Button::DpadDown});
        ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
        ASSERT_FALSE(update(0.05));
        if (!continuing)
            key_callback(window_, GLFW_KEY_L, 0, GLFW_PRESS, 0);
        PadFrame({Button::DpadDown, Button::LeftBumper});
        ASSERT_FALSE(player_->PadHeld(InputAction::Interact));
        const auto result = update(0.1);
        if (continuing)
            EXPECT_FALSE(result);
        else
            EXPECT_EQ(result, HearthAction::Take);
        EXPECT_FALSE(update(0.15));
        key_callback(window_, GLFW_KEY_L, 0, GLFW_RELEASE, 0);
        PadFrame({});
        EXPECT_FALSE(update(0.2));
    }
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

TEST_F(PlayerChoicesTest, LosingPadUseDoesNotRestartAKeyboardOrMouseHold) {
    using Button = GamepadButton;
    using Luminumbra::world::HearthAction;
    ASSERT_TRUE(BindMouseButton(config_, InputAction::Interact, GLFW_MOUSE_BUTTON_4).empty());
    player_->ApplyKeyBindings(config_);
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    for (const bool mouse : {false, true}) {
        raw_.state.connected = true;
        PadFrame({});
        const auto use = [&](int event) {
            if (mouse)
                Mouse(GLFW_MOUSE_BUTTON_4, event);
            else
                key_callback(window_, GLFW_KEY_F, 0, event, 0);
        };
        use(GLFW_PRESS);
        PadFrame({Button::DpadDown});
        ASSERT_TRUE(player_->PadHeld(InputAction::Interact));
        EXPECT_EQ(game->hearthUse.Update(hearth, true, false, 0.0), HearthAction::Add);
        const PlantOffer plant{.ripe = true};
        ASSERT_FALSE(game->plantUse.Update(plant, true, 0.0));
        for (int tick = 1; tick <= 5; ++tick)
            ASSERT_FALSE(game->plantUse.Update(plant, true, tick * 0.1));
        const auto progress = game->plantUse.Progress();
        ASSERT_GT(progress, 0.0f);
        raw_.state.connected = mouse;
        PadFrame({Button::DpadDown, Button::LeftBumper});
        ASSERT_FALSE(player_->PadHeld(InputAction::Interact));
        const bool held = player_->KeyboardOrMouseHeld(InputAction::Interact);
        ASSERT_TRUE(held);
        EXPECT_FALSE(game->hearthUse.Update(hearth, held, false, 0.6));
        EXPECT_FALSE(game->plantUse.Update(plant, held, 0.6));
        EXPECT_GE(game->plantUse.Progress(), progress);
        use(GLFW_RELEASE);
        EXPECT_FALSE(game->hearthUse.Update(hearth, false, false, 0.7));
        EXPECT_FALSE(game->plantUse.Update(plant, false, 0.7));
        PadFrame({});
    }
    app_.hud.game = nullptr;
}

TEST_F(PlayerChoicesTest, ASecondDeviceCannotInheritADisconnectedPadsInteract) {
    using Button = GamepadButton;
    using Luminumbra::world::HearthAction;
    auto game = std::make_unique<HudGameState>();
    app_.hud.game = game.get();
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    const PlayerVerbs verbs{app_, window_, router_, *player_, *camera_, nullptr, *session};
    HearthOffer hearth;
    hearth.id = 1;
    hearth.tap = HearthAction::Add;
    hearth.hold = HearthAction::Light;
    const auto update = [&](double now) {
        return game->hearthUse.Update(hearth, verbs.Down(InputAction::Interact), false, now);
    };
    ASSERT_TRUE(BindMouseButton(config_, InputAction::Interact, GLFW_MOUSE_BUTTON_4).empty());
    player_->ApplyKeyBindings(config_);
    PadFrame({});
    PadFrame({Button::DpadDown});
    ASSERT_TRUE(verbs.Down(InputAction::Interact));
    ASSERT_FALSE(update(0.0));
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    raw_.state.connected = false;
    PadFrame({});
    EXPECT_FALSE(verbs.Down(InputAction::Interact));
    EXPECT_FALSE(update(0.1));
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    EXPECT_FALSE(update(0.2));
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_PRESS);
    EXPECT_FALSE(update(0.3));
    Mouse(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE);
    EXPECT_EQ(update(0.4), HearthAction::Add);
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
    config_.user().keybinds["Sprint"] = GLFW_KEY_K;
    config_.user().keybinds["FarmPlant"] = GLFW_KEY_LEFT_SHIFT;
    config_.user().pad_binds["Interact"] = "RightBumper+X";
    player_->ApplyKeyBindings(config_);
    ASSERT_EQ(player_->key(InputAction::Sprint), GLFW_KEY_K);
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
    config.user().death_cost = "lose";
    const auto file = root / "settings.json";
    ASSERT_TRUE(config.SaveUserOverlay(file));
    const auto loaded = SystemConfig::LoadFromRuntimeRoot(root, file);
    EXPECT_EQ(loaded.user().mouse_binds, config.user().mouse_binds);
    EXPECT_EQ(loaded.user().pad_binds, config.user().pad_binds);
    EXPECT_EQ(loaded.user().toggle_actions, config.user().toggle_actions);
    EXPECT_TRUE(loaded.user().invert_look);
    EXPECT_EQ(loaded.user().color_vision, "deuteranopia");
    EXPECT_EQ(loaded.user().language, "en-US");
    EXPECT_EQ(loaded.user().death_cost, "lose");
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
    if (!next)
        FAIL() << "Expected a NextTool binding after rejecting the unsafe bumper assignment";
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
