// UI page-load test.
//
// Loads every shipped RmlUi document the same way ui_smoke_test does: through a
// live Rml_UIManager backed by a hidden, real OpenGL context. For each document
// we assert LoadDocument returned a non-null ElementDocument and that its <body>
// element parsed at least one child (i.e. the markup was parsed without error).
//
// Approach: LIVE RmlUi context (not a parse-level fallback). This mirrors the
// existing ui_smoke_test harness exactly — a hidden GLFW window provides the GL
// render interface RmlUi needs, and the test GTEST_SKIPs when no GL context can
// be created (e.g. headless CI without a GPU/driver), so it never hard-fails for
// environmental reasons.

#include "gtest/gtest.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <array>
#include <glad/glad.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../support/SessionBodyWorld.h"
#include "app/DebugOverlays.h"
#include "app/GameScreens.h"
#include "app/HudGameState.h"
#include "app/InputCallbacks.h"
#include "app/PlayerChoices.h"
#include "app/PlayerVerbs.h"
#include "app/ProcgenPalettes.h"
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "input/GlfwGamepadBackend.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/SessionAction.h"
#include "player/InputActions.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "session/PlayTogetherMenu.h"
#include "ui/ContainerPage.h"
#include "ui/Rml_UIManager.h"

namespace fs = std::filesystem;

namespace {

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

// Hidden, real OpenGL context — identical setup to ui_smoke_test so RmlUi's GL
// render interface initializes. ready == false means GL is unavailable and the
// test should skip rather than fail.
class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;

        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

        m_window = glfwCreateWindow(800, 600, "ui_page_load_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed";
            return;
        }

        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }

        m_ready = true;
    }

    ~HiddenGlContext() {
        if (m_window) {
            glfwDestroyWindow(m_window);
        }
        if (m_glfw_initialized) {
            glfwTerminate();
        }
    }

    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }
    GLFWwindow* window() const {
        return m_window;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

fs::path SourceRoot() {
    return fs::weakly_canonical(fs::path(LUMINUMBRA_SOURCE_ROOT));
}

// Locate the document the manager just loaded by its <body> id. Every shipped
// document sets a stable id on its body (main_menu, settings, hud, ...).
Rml::ElementDocument* FindDocumentByBodyId(Rml::Context* context, const char* body_id) {
    if (!context) {
        return nullptr;
    }
    for (int i = 0; i < context->GetNumDocuments(); ++i) {
        Rml::ElementDocument* candidate = context->GetDocument(i);
        if (candidate && candidate->GetElementById(body_id)) {
            return candidate;
        }
    }
    return nullptr;
}

class HudKeyboardTest : public testing::Test {
protected:
    void SetUp() override {
        if (!context.ready()) {
            GTEST_SKIP() << context.error();
        }
        ui = std::make_unique<Luminumbra::Client::RmlUiManager>(SourceRoot().string() + "/");
        ui->Init(context.window(), nullptr);
        ASSERT_NE(ui->GetContext(), nullptr);
        ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui->Documents()));
        luminumbra::body::BodyState initial;
        initial.key = {luminumbra::body::BodyKind::Avatar, 1, 1};
        initial.position_mm = {320000, 12000, 320000};
        player = std::make_unique<Luminumbra::Client::LocalBodyHost>(camera, initial);
        player->ApplyKeyBindings(key_config);
        bindings.localBody = player.get();
        bindings.app = &app;
        bindings.router = &router;
        bindings.systemConfig = &key_config;
        bindings.windowState = &key_window;
        bindings.in_world = true;
        bindings.uiManager = &ui;
        glfwSetWindowUserPointer(context.window(), &bindings);

        ui->RequestLoadDocument("hud.rml");
        ui->Update();
        hud = ui->GetContext()->GetDocument("hud");
        ASSERT_NE(hud, nullptr);
        ASSERT_EQ(ui->GetContext()->GetFocusElement(), hud);
    }

    void TearDown() override {
        if (ui) {
            glfwSetWindowUserPointer(context.window(), nullptr);
            if (ui->GetContext())
                ui->Shutdown();
        }
    }

    // The shipped HUD has no text field, so the tests put their own block in it.
    Rml::Element* AddHudBlock() {
        return hud->AppendChild(hud->CreateElement("div"));
    }

    void DropKey(int action) {
        constexpr auto drop = Luminumbra::Client::InputAction::FarmDropSeed;
        const auto& def = Luminumbra::Client::kInputActionDefs[static_cast<std::size_t>(drop)];
        const int key = def.default_key;
        EXPECT_EQ(key, GLFW_KEY_B);
        Luminumbra::Client::App::key_callback(context.window(), key, 0, action, 0);
    }

    bool SampleDrop(int action) {
        DropKey(action);
        return player->Commands().TakeSeedDrops() == 1;
    }

    HiddenGlContext context;
    std::unique_ptr<Luminumbra::Client::App::HudGameState> game_state;
    Luminumbra::Rendering::Camera camera;
    std::unique_ptr<Luminumbra::Client::LocalBodyHost> player;
    std::unique_ptr<Luminumbra::Client::RmlUiManager> ui;
    Rml::ElementDocument* hud = nullptr;
    Luminumbra::Client::App::ClientAppContext app;
    Luminumbra::Client::App::UiInputRouter router;
    luminumbra::core::SystemConfig key_config;
    Luminumbra::Client::App::WindowState key_window;
    Luminumbra::Client::App::InputCallbackBindings bindings;
};

TEST_F(HudKeyboardTest, GroundSeedsRequireAReleasedPressEvenAfterASameBatchPause) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    std::string error;
    session.SetItems(luminumbra::game::ItemCatalogue::Installed(SourceRoot(), error));
    ASSERT_NE(session.Items(), nullptr) << error;
    ASSERT_TRUE(session.CreateWorld("HUD seeds", "1337", "default"));
    const auto dispatch = [&] {
        Luminumbra::Client::App::DispatchSeedDrops(*player, session, {1, 0, 0});
        return session.GetGroundObjects().size();
    };
    const auto sample = [&](int action) {
        DropKey(action);
        return dispatch();
    };
    EXPECT_EQ(sample(GLFW_PRESS), 0u);
    EXPECT_EQ(sample(GLFW_RELEASE), 0u);
    EXPECT_EQ(sample(GLFW_PRESS), 1u);
    EXPECT_EQ(sample(GLFW_REPEAT), 1u);
    EXPECT_EQ(sample(GLFW_RELEASE), 1u);
    app.hud.paused = true;
    Luminumbra::Client::App::RefreshInputOwnership(context.window());
    ASSERT_FALSE(router.GameplayAllowed());
    app.hud.paused = false;
    Luminumbra::Client::App::RefreshInputOwnership(context.window());
    EXPECT_EQ(sample(GLFW_PRESS), 1u);
    EXPECT_EQ(sample(GLFW_REPEAT), 1u);
    EXPECT_EQ(sample(GLFW_RELEASE), 1u);
    EXPECT_EQ(sample(GLFW_PRESS), 2u);
    EXPECT_EQ(session.GetFarmingController().seeds, 3);
    DropKey(GLFW_RELEASE);
    DropKey(GLFW_PRESS);
    DropKey(GLFW_RELEASE);
    EXPECT_EQ(dispatch(), 3u);
    EXPECT_EQ(dispatch(), 3u);
    DropKey(GLFW_PRESS);
    DropKey(GLFW_RELEASE);
    app.hud.paused = true;
    Luminumbra::Client::App::RefreshInputOwnership(context.window());
    app.hud.paused = false;
    Luminumbra::Client::App::RefreshInputOwnership(context.window());
    EXPECT_EQ(dispatch(), 3u);
    EXPECT_EQ(session.GetFarmingController().seeds, 2);
}

TEST_F(HudKeyboardTest, DefaultFocusAllowsOneSeedDropPerPressAndTypingBlocksDrops) {
    EXPECT_FALSE(ui->HasInputInteraction());
    EXPECT_FALSE(ui->HasTextInputFocus());
    EXPECT_FALSE(SampleDrop(GLFW_PRESS)) << "A key held through world entry must not fire";
    EXPECT_EQ(router.Owner(), Luminumbra::Client::App::InputOwner::Gameplay);
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
    EXPECT_FALSE(SampleDrop(GLFW_REPEAT));
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));

    // Keep the same in-world document so only the focused control can take the key.
    auto* block = AddHudBlock();
    ASSERT_NE(block, nullptr);
    block->SetInnerRML(R"(<input type="text" id="chat"/>)");
    ui->Update();
    auto* field = hud->GetElementById("chat");
    ASSERT_NE(field, nullptr);
    ASSERT_TRUE(field->Focus());
    EXPECT_TRUE(ui->HasInputInteraction());
    EXPECT_TRUE(ui->HasTextInputFocus());
    EXPECT_FALSE(SampleDrop(GLFW_PRESS));
    EXPECT_EQ(router.Owner(), Luminumbra::Client::App::InputOwner::RmlUi);

    ASSERT_TRUE(hud->Focus());
    EXPECT_FALSE(SampleDrop(GLFW_REPEAT));
    EXPECT_FALSE(router.GameplayKeyAllowed(GLFW_KEY_B));
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
    EXPECT_FALSE(SampleDrop(GLFW_REPEAT));
}

TEST_F(HudKeyboardTest, NearestEditableDeclarationControlsKeyboardCapture) {
    auto* block = AddHudBlock();
    ASSERT_NE(block, nullptr);
    block->SetInnerRML(R"(<div contenteditable="true"><span id="line">Text</span></div>)");
    ui->Update();
    auto* line = hud->GetElementById("line");
    ASSERT_NE(line, nullptr);
    ASSERT_TRUE(line->Focus());
    EXPECT_TRUE(ui->HasTextInputFocus());
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_FALSE(SampleDrop(GLFW_PRESS));
    EXPECT_EQ(router.Owner(), Luminumbra::Client::App::InputOwner::RmlUi);

    line->SetAttribute("contenteditable", "false");
    EXPECT_FALSE(ui->HasInputInteraction());
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
}

TEST_F(HudKeyboardTest, ModalBodyBlocksSeedDropUntilReleaseAfterClosing) {
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    // A modal owns the keyboard even with focus on its body and no pause flag set.
    auto* menu = ui->GetContext()->LoadDocument("data/ui/pause.rml");
    ASSERT_NE(menu, nullptr);
    menu->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::Document);
    ASSERT_EQ(ui->GetContext()->GetFocusElement(), menu);
    EXPECT_TRUE(ui->HasInputInteraction());
    EXPECT_FALSE(ui->HasTextInputFocus());
    EXPECT_FALSE(SampleDrop(GLFW_PRESS));
    EXPECT_EQ(router.Owner(), Luminumbra::Client::App::InputOwner::RmlUi);

    menu->Close();
    ui->Update();
    ASSERT_TRUE(hud->Focus());
    EXPECT_FALSE(SampleDrop(GLFW_REPEAT));
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
}

} // namespace

static void AwaitWorldCatalog(Luminumbra::Client::Rml_UIManager& ui,
                              Rml::ElementDocument* document) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (document && document->HasAttribute("data-worlds-pending") &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ui.Update();
    }
    ASSERT_NE(document, nullptr);
    EXPECT_FALSE(document->HasAttribute("data-worlds-pending"));
}

// Every shipped document loads into a live RmlUi context and parses a populated
// <body>. The body id is the document's stable root id (matches the authored
// `<body id="...">`); a non-null lookup + a populated child list proves the
// document parsed without a fatal markup error.
TEST(UiPageLoadTest, EveryShippedDocumentLoadsWithAPopulatedBody) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct PageSpec {
        const char* path;    // relative to data/ui
        const char* body_id; // authored <body id="...">
        bool optional;       // skip the check if the file is not shipped
    };

    const std::vector<PageSpec> pages = {
        {"main_menu.rml", "main_menu", false},
        {"settings.rml", "settings", false},
        {"world_creation.rml", "world_creation", false},
        {"world_selection.rml", "world_selection", false},
        {"play_together.rml", "play_together", false},
        {"container.rml", "container", false},
        {"hud.rml", "hud", true},
        {"hud_layout.rml", "hud_layout", false},
        {"pause.rml", "pause", true},
        {"window.rml", "window", false},
    };

    int documents_loaded = 0;
    for (const PageSpec& page : pages) {
        const fs::path document_path = source_root / "data/ui" / page.path;
        if (!fs::exists(document_path)) {
            if (page.optional) {
                continue; // not shipped — nothing to check
            }
            ADD_FAILURE() << "required document missing: " << document_path.string();
            continue;
        }

        ui.RequestLoadDocument(page.path);
        ui.Update();

        Rml::ElementDocument* document = FindDocumentByBodyId(ui.GetContext(), page.body_id);
        ASSERT_NE(document, nullptr) << page.path << " — LoadDocument returned null or body #"
                                     << page.body_id << " was not parsed";

        // The document IS the <body> element in RmlUi's tree. A parsed page must
        // contain at least one child element.
        EXPECT_GT(document->GetNumChildren(), 0)
            << page.path << " — body has no children (markup parsed empty)";

        ++documents_loaded;

        // Unload so the next document's body-id lookup is unambiguous.
        ui.GetContext()->UnloadDocument(document);
        ui.Update();
    }

    EXPECT_GE(documents_loaded, 4) << "at least the four core documents must load";

    ui.Shutdown();
}

namespace {
bool Shown(Rml::ElementDocument* page, const char* id) {
    auto* element = page->GetElementById(id);
    return element && !element->IsClassSet("hidden");
}
} // namespace

namespace {
class HudPadTest : public HudKeyboardTest {
protected:
    using Button = Luminumbra::Client::Input::GamepadButton;
    using Axis = Luminumbra::Client::Input::GamepadAxis;

    struct Backend final : Luminumbra::Client::Input::IGamepadBackend {
        Luminumbra::Client::Input::GamepadRawState state;
        const char* Name() const override {
            return "test";
        }
        Luminumbra::Client::Input::GamepadRawState Poll() override {
            return state;
        }
    };

    void SetUp() override {
        HudKeyboardTest::SetUp();
        if (HasFatalFailure() || !context.ready()) {
            return;
        }
        camera = std::make_unique<Luminumbra::Rendering::Camera>();
        luminumbra::body::BodyState initial;
        initial.key = {luminumbra::body::BodyKind::Avatar, 7, 1};
        initial.control_epoch = 1;
        initial.session_epoch = 1;
        player = std::make_unique<Luminumbra::Client::LocalBodyHost>(*camera, initial);
        bindings.camera = &camera;
        bindings.localBody = player.get();
        Luminumbra::Client::App::WirePauseMenu(context.window(), *ui, {});
        backend.state.connected = true;
        backend.state.device_id = 1;
        Frame();
        ASSERT_TRUE(router.GameplayAllowed());
    }

    Luminumbra::Client::Input::GamepadFrame Poll() {
        namespace App = Luminumbra::Client::App;
        App::RefreshInputOwnership(context.window());
        const auto gate = Luminumbra::Client::Input::MakeGamepadGate(router);
        return App::PollGamepad(context.window(), pad, gate, glfwGetTime());
    }

    void Frame() {
        namespace App = Luminumbra::Client::App;
        const auto frame = Poll();
        EXPECT_TRUE(frame.held.none());
        EXPECT_TRUE(frame.pressed.none());
        EXPECT_EQ(frame.move_y, 0.0f);
        EXPECT_EQ(frame.look_x, 0.0f);
        ui->Update();
        App::RefreshInputOwnership(context.window());
        app.hud.freeCamera.ShowPlayer(*camera);
        player->ApplyGamepadFrame(frame, 0.05);
        App::UpdateFreeCamera(context.window(), 0.05f);
    }

    void Set(Button button, bool down) {
        backend.state.buttons.set(static_cast<std::size_t>(button), down);
        Frame();
    }

    void Tap(Button button) {
        Set(button, true);
        Set(button, false);
    }

    void Sticks(float amount) {
        backend.state.axes[static_cast<std::size_t>(Axis::LeftY)] = amount;
        backend.state.axes[static_cast<std::size_t>(Axis::RightX)] = amount;
        Frame();
    }

    Backend backend;
    luminumbra::core::SystemConfig config;
    Luminumbra::Client::Input::GamepadInput pad{backend};
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    std::unique_ptr<Luminumbra::Client::LocalBodyHost> player;
};

TEST_F(HudPadTest, StartNavigatesToCameraAndOnlyFreshInputControlsIt) {
    const auto position = camera->Position;
    const float yaw = camera->Yaw;
    Set(Button::Start, true);
    Frame();
    ASSERT_TRUE(app.hud.paused);
    Set(Button::Start, false);
    auto* pause_page = ui->GetContext()->GetDocument("pause");
    ASSERT_NE(pause_page, nullptr);
    Tap(Button::DpadDown);
    Tap(Button::DpadDown);
    ASSERT_EQ(ui->GetContext()->GetFocusElement(), pause_page->GetElementById("free_camera_btn"));
    Sticks(1.0f);
    Set(Button::A, true);
    ASSERT_FALSE(app.hud.paused);
    auto& view = app.hud.freeCamera;
    ASSERT_TRUE(view.active());
    Frame();
    EXPECT_FALSE(view.TakeScreenshotRequest()) << "confirm is still held";
    EXPECT_EQ(camera->Position, position);
    EXPECT_EQ(camera->Yaw, yaw);
    Set(Button::A, false);
    Sticks(0.0f);
    Sticks(1.0f);
    EXPECT_NE(camera->Position, position);
    EXPECT_GT(camera->Yaw, yaw);
    ASSERT_TRUE(player->Dispatch(1, [](const auto& intent) {
        return intent.edges.empty() && intent.held == 0 && intent.look_yaw == 0 &&
               intent.look_pitch == 0 && intent.axes == luminumbra::body::BodyIntentV1{}.axes;
    }));
    Tap(Button::A);
    EXPECT_TRUE(view.TakeScreenshotRequest());
    EXPECT_FALSE(view.TakeScreenshotRequest());

    const auto moved = camera->Position;
    Luminumbra::Client::App::window_focus_callback(context.window(), GLFW_FALSE);
    Set(Button::A, true);
    Luminumbra::Client::App::window_focus_callback(context.window(), GLFW_TRUE);
    Frame();
    EXPECT_EQ(camera->Position, moved);
    EXPECT_FALSE(view.TakeScreenshotRequest());
    backend.state.connected = false;
    Frame();
    backend.state.connected = true;
    Set(Button::B, true);
    EXPECT_TRUE(view.active()) << "buttons held on reconnect do nothing";
    EXPECT_FALSE(view.TakeScreenshotRequest());
    Set(Button::B, false);
    Set(Button::B, true);
    ASSERT_FALSE(view.active());
    EXPECT_EQ(camera->Position, position);
    EXPECT_EQ(camera->Yaw, yaw);
    Frame();
    Set(Button::B, false);
    Set(Button::A, false);
    Sticks(0.0f);
    EXPECT_TRUE(router.GameplayAllowed());
    EXPECT_TRUE(player->TakeFeedback().empty());
}

TEST_F(HudPadTest, CameraUsesItsOwnVerticalAndSpeedBindings) {
    namespace App = Luminumbra::Client::App;
    using Luminumbra::Client::FreeCamera;
    App::SetFreeCamera(context.window(), true);
    Frame();
    ASSERT_TRUE(app.hud.freeCamera.active());
    const float start = camera->Position.y;
    Tap(Button::RightBumper);
    EXPECT_FLOAT_EQ(camera->Position.y, start + 0.05f * FreeCamera::kSpeed);
    Tap(Button::LeftBumper);
    EXPECT_FLOAT_EQ(camera->Position.y, start);
    Set(Button::LeftStick, true);
    Tap(Button::RightBumper);
    Set(Button::LeftStick, false);
    const float fast = start + 0.05f * FreeCamera::kFastSpeed;
    EXPECT_FLOAT_EQ(camera->Position.y, fast);

    config.user().pad_binds["NoclipUp"] = "RightBumper+X";
    pad.SetBindings(App::ResolvePadBindings(config));
    Set(Button::RightBumper, true);
    EXPECT_FLOAT_EQ(camera->Position.y, fast);
    Tap(Button::X);
    Set(Button::RightBumper, false);
    EXPECT_FLOAT_EQ(camera->Position.y, fast + 0.05f * FreeCamera::kSpeed);
    EXPECT_EQ(pad.Tool(), Luminumbra::Client::Input::PadTool::Hands);
}

TEST_F(HudPadTest, SeedsPlantAndTendARipeCropAndTheHudFollowsTheLastDevice) {
    namespace App = Luminumbra::Client::App;
    namespace Farm = luminumbra::foliage;
    namespace Components = Luminumbra::Components;
    App::WindowState window_state;
    bindings.windowState = &window_state;
    bindings.systemConfig = &config;
    config.user().keybinds["FarmPlant"] = GLFW_KEY_F;
    player->ApplyKeyBindings(config);
    const Luminumbra::TestSupport::HeadlessRoot root;
    auto jobs = std::make_unique<Luminumbra::JobSystem>();
    jobs->startup(1);
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(jobs.get());
    ASSERT_TRUE(session->CreateTransientWorld("Farming", "1337", "default"));
    game_state = std::make_unique<App::HudGameState>();
    app.hud.game = game_state.get();
    game_state->farmSpecies.Update(0.0, SourceRoot() / "data/common/foliage/species");
    ASSERT_FALSE(game_state->farmSpecies.all().empty());
    camera->Position = Luminumbra::TestSupport::StandingEye(*session, 100.0f, 100.0f);
    camera->Front = {0.0f, 0.0f, -1.0f};
    const App::PlayerVerbs verbs{
        app, context.window(), router, *player, *camera, nullptr, *session};
    App::ProcgenPlantState plants;
    bool busy = true;
    const auto play = [&] {
        player->ApplyGamepadFrame(Poll(), 0.016);
        // Another use prompt owns F, which is also the player's planting key.
        game_state->usePrompt = busy ? "F to open" : "";
        static_cast<void>(App::HandleFarmingVerbs(verbs, plants, busy, {}));
    };
    const auto press = [&](Button button, bool down) {
        backend.state.buttons.set(static_cast<std::size_t>(button), down);
        play();
    };
    const auto seeds = game_state->farming.seeds;
    press(Button::RightBumper, true);
    auto& trigger = backend.state.axes[static_cast<std::size_t>(Axis::RightTrigger)];
    trigger = 1.0f;
    press(Button::RightBumper, false);
    ASSERT_EQ(game_state->farming.seeds, seeds - 1);
    play();
    EXPECT_EQ(game_state->farming.seeds, seeds - 1);
    trigger = 0.0f;
    play();

    auto& registry = session->GetRegistry();
    const auto crop = Farm::FarmingController::NearestPlant(registry, {100.0f, 0.0f, 97.0f}, 0.1f);
    ASSERT_TRUE(crop != entt::null);
    busy = false;
    registry.patch<Components::PlantGrowthComponent>(
        crop, [](Components::PlantGrowthComponent& value) {
            value.stage = static_cast<std::uint8_t>(Components::PlantStage::Mature);
            value.stress_points = 1000;
        });
    const auto& growth = registry.get<Components::PlantGrowthComponent>(crop);
    const auto before = growth.tended;
    press(Button::RightBumper, true);
    press(Button::DpadLeft, true);
    press(Button::DpadLeft, false);
    ASSERT_TRUE(registry.valid(crop));
    EXPECT_GT(growth.tended, before);
    EXPECT_EQ(growth.stress_points, 1000u);
    press(Button::DpadRight, true);
    press(Button::DpadRight, false);
    press(Button::RightBumper, false);
    ASSERT_TRUE(registry.valid(crop));
    EXPECT_LT(growth.stress_points, 1000u);
    EXPECT_EQ(game_state->farming.harvests, 0);

    const auto draw = [&] {
        App::UpdateGameplayHud(app,
                               *player,
                               GameState::IN_GAME,
                               context.window(),
                               SourceRoot().string(),
                               camera.get(),
                               ui.get(),
                               nullptr,
                               session.get(),
                               {});
        ui->Update();
    };
    draw();
    auto* hint = ui->HostedElement("farm_hint");
    auto* prompt = ui->HostedElement("use_prompt");
    ASSERT_NE(hint, nullptr);
    ASSERT_NE(prompt, nullptr);
    EXPECT_NE(hint->GetInnerRML().find("RT</strong> plant"), std::string::npos);
    EXPECT_NE(hint->GetInnerRML().find("RB + D-pad left"), std::string::npos);
    EXPECT_NE(prompt->GetInnerRML().find("Seeds"), std::string::npos);
    EXPECT_NE(prompt->GetInnerRML().find("Harvest"), std::string::npos);
    App::key_callback(context.window(), GLFW_KEY_W, 0, GLFW_PRESS, 0);
    App::key_callback(context.window(), GLFW_KEY_W, 0, GLFW_RELEASE, 0);
    draw();
    const auto key = App::KeyDisplayLabel(GLFW_KEY_F);
    EXPECT_NE(hint->GetInnerRML().find(key + "</strong> plant"), std::string::npos);
    EXPECT_EQ(hint->GetInnerRML().find("RT</strong>"), std::string::npos);
    EXPECT_TRUE(prompt->IsClassSet("hidden"));
    EXPECT_TRUE(prompt->GetInnerRML().empty());
    press(Button::DpadDown, true);
    EXPECT_EQ(game_state->farming.harvests, 0);
    press(Button::DpadDown, false);
    EXPECT_EQ(game_state->farming.harvests, 1);
    bindings.windowState = nullptr;
}

TEST_F(HudPadTest, DamagedShortcutsLeaveSettingsReachableOnEitherDevice) {
    namespace App = Luminumbra::Client::App;
    App::WindowState window_state;
    bindings.windowState = &window_state;
    bindings.systemConfig = &config;
    config.user().keybinds = {
        {"Screenshot", GLFW_KEY_F8}, {"Pause", GLFW_KEY_ENTER}, {"Pack", GLFW_KEY_TAB}};
    config.user().pad_binds = {{"Interact", ""}, {"StanceTrimDown", ""}, {"Pause", "DpadDown"}};
    player->ApplyKeyBindings(config);
    pad.SetBindings(App::ResolvePadBindings(config));
    const auto key = [&](int code) {
        App::key_callback(context.window(), code, 0, GLFW_PRESS, 0);
        App::key_callback(context.window(), code, 0, GLFW_RELEASE, 0);
        ui->Update();
        App::RefreshInputOwnership(context.window());
    };
    key(GLFW_KEY_ESCAPE);
    ASSERT_TRUE(app.hud.paused);
    key(GLFW_KEY_DOWN);
    key(GLFW_KEY_ENTER);
    ASSERT_NE(ui->GetContext()->GetDocument("settings"), nullptr);
    key(GLFW_KEY_ESCAPE);
    ASSERT_NE(ui->GetContext()->GetDocument("pause"), nullptr);
    key(GLFW_KEY_ESCAPE);
    EXPECT_TRUE(router.GameplayAllowed());

    App::SetContainerOpen(context.window(), App::ContainerScreen::kPackOnly);
    ui->Update();
    key(GLFW_KEY_TAB);
    EXPECT_NE(app.hud.containerOpen, 0u);
    key(GLFW_KEY_ESCAPE);
    ASSERT_TRUE(router.GameplayAllowed());
    bindings.windowState = nullptr;

    Frame();
    Tap(Button::Start);
    ASSERT_TRUE(app.hud.paused);
    Tap(Button::DpadDown);
    Tap(Button::A);
    ASSERT_NE(ui->GetContext()->GetDocument("settings"), nullptr);
    Tap(Button::B);
    ASSERT_NE(ui->GetContext()->GetDocument("pause"), nullptr);
    Tap(Button::B);
    EXPECT_TRUE(router.GameplayAllowed());
}

TEST_F(HudPadTest, SettingsClearsRemovedBindingsAndCancelsCaptureOnDeparture) {
    namespace App = Luminumbra::Client::App;
    using Luminumbra::Client::InputAction;
    bindings.systemConfig = &config;
    Luminumbra::Client::SettingsBridge settings;
    settings.BeginRebind = [this](const std::string& action) {
        if (action == "NextTool")
            app.hud.rebindCaptureAction = static_cast<int>(InputAction::NextTool);
    };
    App::WirePlayerChoices(settings,
                           {.app = app,
                            .config = config,
                            .pad = pad,
                            .apply = {},
                            .set_color_vision = {},
                            .set_language = {}});
    ui->SetSettingsBridge(std::move(settings));
    Tap(Button::Start);
    Tap(Button::DpadDown);
    Tap(Button::A);
    auto* page = ui->GetContext()->GetDocument("settings");
    ASSERT_NE(page, nullptr);
    EXPECT_EQ(page->GetElementById("setting_toggle_Crouch"), nullptr);
    auto* chip = page->GetElementById("kb_NextTool");
    auto* status = page->GetElementById("keybind_status");
    ASSERT_NE(chip, nullptr);
    ASSERT_NE(status, nullptr);
    for (const auto* id : {"settings_defaults", "settings_revert"}) {
        SCOPED_TRACE(id);
        ASSERT_TRUE(
            App::BindMouseButton(config, InputAction::NextTool, GLFW_MOUSE_BUTTON_4).empty());
        app.hud.rebindStatus = "conflict";
        ui->RefreshDeveloperSettings();
        ASSERT_EQ(chip->GetInnerRML(), "mouse 4");
        ASSERT_EQ(status->GetInnerRML(), "conflict");
        auto* button = page->GetElementById(id);
        ASSERT_NE(button, nullptr);
        button->Click();
        EXPECT_TRUE(chip->GetInnerRML().empty());
        EXPECT_TRUE(status->GetInnerRML().empty());
        EXPECT_FALSE(config.user().toggle_actions.contains("Crouch"));
    }
    auto* pad_chip = page->GetElementById("pad_NextTool");
    ASSERT_NE(pad_chip, nullptr);
    pad_chip->Click();
    ASSERT_TRUE(app.hud.rebindCapturePad);
    EXPECT_NE(status->GetInnerRML().find("Hold Back"), std::string::npos);
    Set(Button::RightBumper, true);
    ASSERT_EQ(app.hud.rebindPadModifier, static_cast<int>(Button::RightBumper));
    ui->RequestLoadDocument("play_together.rml");
    ui->Update();
    ASSERT_NE(ui->GetContext()->GetDocument("play_together"), nullptr);
    EXPECT_EQ(app.hud.rebindCaptureAction, -1);
    EXPECT_FALSE(app.hud.rebindCapturePad);
    EXPECT_EQ(app.hud.rebindPadModifier, -1);
    Set(Button::RightBumper, false);
    EXPECT_EQ(router.NavigationOwner(), App::InputOwner::RmlUi);
    EXPECT_FALSE(config.user().pad_binds.contains("NextTool"));
}

TEST_F(HudPadTest, RebindingPackKeepsTheAdvertisedCloseButtonsAndEatShortcut) {
    namespace App = Luminumbra::Client::App;
    namespace UI = Luminumbra::Client::UI;
    config.user().pad_binds = {{"Grab", "Back"}, {"Pack", "Y"}};
    pad.SetBindings(App::ResolvePadBindings(config));
    ASSERT_EQ(pad.Bindings().Get(Luminumbra::Client::InputAction::Pack), Button::Y);
    game_state = std::make_unique<App::HudGameState>();
    app.hud.game = game_state.get();
    game_state->containerScreen.Bind(*ui);
    for (const auto close : {Button::B, Button::Back}) {
        App::SetContainerOpen(context.window(), App::ContainerScreen::kPackOnly);
        Frame();
        auto* page = ui->GetContext()->GetDocument("container");
        ASSERT_NE(page, nullptr);
        EXPECT_NE(page->GetInnerRML().find("B or Back always closes"), std::string::npos);
        UI::ContainerView view;
        view.pack.resize(1);
        view.pack.front().name = "Berries";
        view.pack.front().can_eat = true;
        UI::DrawContainer(*page, view);
        int eats = 0;
        UI::BindContainer(*page,
                          {.drop = {},
                           .hold = {},
                           .eat =
                               [&](UI::ItemSpot spot) {
                                   EXPECT_EQ(spot.side, UI::ItemSide::Pack);
                                   EXPECT_EQ(spot.slot, 0u);
                                   ++eats;
                               },
                           .take_all = {}});
        ui->Update();
        Tap(Button::Y);
        EXPECT_EQ(eats, 1);
        EXPECT_NE(app.hud.containerOpen, 0u);
        Tap(close);
        EXPECT_EQ(app.hud.containerOpen, 0u);
        EXPECT_TRUE(router.GameplayAllowed());
    }
}

TEST_F(HudPadTest, StartSavesSettingsBeforeResuming) {
    int saves = 0;
    std::string saved_button;
    bindings.systemConfig = &config;
    Luminumbra::Client::SettingsBridge settings;
    settings.BeginRebind = [this](const std::string& action) {
        if (action == "Screenshot") {
            app.hud.rebindCaptureAction =
                static_cast<int>(Luminumbra::Client::InputAction::Screenshot);
        }
    };
    settings.Save = [&] {
        ++saves;
        const auto& buttons = config.user().pad_binds;
        if (const auto it = buttons.find("Screenshot"); it != buttons.end()) {
            saved_button = it->second;
        }
        return true;
    };
    Luminumbra::Client::App::WirePlayerChoices(settings,
                                               {.app = app,
                                                .config = config,
                                                .pad = pad,
                                                .apply = {},
                                                .set_color_vision = {},
                                                .set_language = {}});
    ui->SetSettingsBridge(std::move(settings));
    Tap(Button::Start);
    ASSERT_TRUE(app.hud.paused);
    Tap(Button::DpadDown);
    Tap(Button::A);
    auto* page = ui->GetContext()->GetDocument("settings");
    ASSERT_NE(page, nullptr);
    auto* chip = page->GetElementById("pad_Screenshot");
    ASSERT_NE(chip, nullptr);
    const auto navigate = [&](Rml::Element* target) {
        for (int step = 0; step < 150 && ui->GetContext()->GetFocusElement() != target; ++step) {
            Tap(Button::RightBumper);
        }
        return target && ui->GetContext()->GetFocusElement() == target;
    };
    ASSERT_TRUE(navigate(page->GetElementById("tab_controls")));
    Tap(Button::A);
    ASSERT_TRUE(navigate(chip->GetParentNode()));
    Tap(Button::A);
    ASSERT_GE(app.hud.rebindCaptureAction, 0);
    ASSERT_FALSE(app.hud.rebindCapturePad);
    Tap(Button::B);
    ASSERT_LT(app.hud.rebindCaptureAction, 0);
    ASSERT_TRUE(app.hud.paused);
    ASSERT_EQ(router.NavigationOwner(), Luminumbra::Client::App::InputOwner::RmlUi);
    ASSERT_EQ(ui->GetContext()->GetFocusElement(), chip->GetParentNode());
    EXPECT_FALSE(config.user().keybinds.contains("Screenshot"));
    Tap(Button::DpadDown);
    ASSERT_EQ(ui->GetContext()->GetFocusElement(), chip);
    Tap(Button::A);
    ASSERT_TRUE(app.hud.rebindCapturePad);
    Tap(Button::X);
    ASSERT_EQ(chip->GetInnerRML(), "X");
    EXPECT_EQ(saves, 0);
    Tap(Button::Start);
    EXPECT_EQ(saves, 1);
    EXPECT_EQ(saved_button, "X");
    EXPECT_TRUE(app.hud.paused);
    ASSERT_NE(ui->GetContext()->GetDocument("pause"), nullptr);
    Tap(Button::Start);
    EXPECT_FALSE(app.hud.paused);
    EXPECT_EQ(saves, 1);
    EXPECT_TRUE(router.GameplayAllowed());
}

} // namespace

// From the state that GLFW reports for a pad to the place that is chosen on the page.
TEST_F(HudKeyboardTest, TheDpadWalksThePlacesOfAChest) {
    namespace App = Luminumbra::Client::App;
    namespace Support = Luminumbra::TestSupport;
    namespace World = Luminumbra::world;
    using namespace Luminumbra::Client::Input;
    Support::HeadlessRoot root;
    auto jobs = std::make_unique<Luminumbra::JobSystem>();
    jobs->startup(1);
    World::SessionPlayers players;
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    std::string error;
    const auto items = luminumbra::game::ItemCatalogue::Installed(SourceRoot(), error);
    ASSERT_TRUE(items) << error;
    auto session = Support::SessionBodyWorld(
        root.root_string(), *jobs, players, {}, [&](World::GameSession& world) {
            world.SetItems(items);
            ASSERT_TRUE(world.RegisterPlayModules(error)) << error;
        });
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto eye = Support::StandingEye(*session, 100.0f, 100.0f);
    for (int step = 0; step <= 10; ++step) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        if (step == 0) {
            record.events.push_back(Support::Arrival(1, eye));
        }
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
    }
    const float height = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 101.5f);
    const glm::vec3 target{100.6f, height, 101.5f};
    const auto at = World::SessionActionAim(target);
    ASSERT_TRUE(at);
    auto* containers = session->PlacedContainers();
    ASSERT_NE(containers, nullptr);
    const auto chest = containers->Place("ruin_chest", *at, 0);
    ASSERT_NE(chest, 0u);
    game_state = std::make_unique<App::HudGameState>();
    app.hud.game = game_state.get();
    game_state->containerScreen.Bind(*ui);
    Luminumbra::Rendering::Camera camera(eye);
    camera.Front = glm::normalize(target - eye);
    luminumbra::body::BodyState initial;
    initial.key = Luminumbra::World::SessionBodyKey(1);
    initial.session_epoch = 1;
    initial.control_epoch = 1;
    auto host = std::make_unique<Luminumbra::Client::LocalBodyHost>(camera, initial);
    bindings.localBody = host.get();
    const App::PlayerVerbs verbs{app, context.window(), router, *host, camera, nullptr, *session};
    std::vector<World::ContainerRequest> requests;
    const App::ContainerHands hands{
        .session = *session,
        .body = 1,
        .send = [&](const auto& request) { requests.push_back(request); },
        .pack = {}};
    struct Pad final : IGamepadBackend {
        GLFWgamepadstate state{};
        const char* Name() const override {
            return "test";
        }
        GamepadRawState Poll() override {
            return ConvertGlfwGamepadState(0, state);
        }
    } backend;
    backend.state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = -1;
    backend.state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = -1;
    GamepadInput pad(backend);
    const auto frame = [&] {
        const auto play = Luminumbra::Client::App::PollGamepad(
            context.window(), pad, MakeGamepadGate(router), glfwGetTime());
        EXPECT_TRUE(play.pressed.none()) << "the player must not act";
        EXPECT_TRUE(play.held.none());
        host->ApplyGamepadFrame(play, 0.016);
        ui->Update();
        Luminumbra::Client::App::RefreshInputOwnership(context.window());
    };
    const auto tap = [&](int button) {
        backend.state.buttons[button] = GLFW_PRESS;
        frame();
        backend.state.buttons[button] = GLFW_RELEASE;
        frame();
    };
    const auto focus = [&] {
        const auto* element = ui->GetContext()->GetFocusElement();
        return element ? element->GetId() : std::string();
    };
    for (const auto size : {Rml::Vector2i(800, 600), Rml::Vector2i(3440, 1440)}) {
        SCOPED_TRACE(size.x);
        glfwSetWindowSize(context.window(), size.x, size.y);
        Luminumbra::Client::App::RefreshInputOwnership(context.window());
        frame();
        ASSERT_TRUE(App::HandleContainerVerbs(verbs, hands, false, 0.0));
        EXPECT_EQ(app.hud.containerOpen, 0u);
        EXPECT_TRUE(requests.empty());
        backend.state.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] = GLFW_PRESS;
        const auto opening = Luminumbra::Client::App::PollGamepad(
            context.window(), pad, MakeGamepadGate(router), glfwGetTime());
        ASSERT_TRUE(opening.pressed.test(
            static_cast<std::size_t>(Luminumbra::Client::InputAction::Interact)));
        host->ApplyGamepadFrame(opening, 0.016);
        ASSERT_TRUE(App::HandleContainerVerbs(verbs, hands, false, 0.1));
        ASSERT_EQ(requests.size(), 1u);
        EXPECT_EQ(requests.front().act, World::ContainerAct::Open);
        EXPECT_EQ(requests.front().id, chest);
        ASSERT_EQ(app.hud.containerOpen, chest);
        ui->Update();
        auto* page = FindDocumentByBodyId(ui->GetContext(), "container");
        ASSERT_NE(page, nullptr);
        ASSERT_TRUE(game_state->containerScreen.Update(hands, ui.get(), 0.2));
        frame();
        frame();
        ASSERT_EQ(focus(), "chest_0_move") << "held open does not move the selection";
        backend.state.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] = GLFW_RELEASE;
        frame();
        tap(GLFW_GAMEPAD_BUTTON_DPAD_RIGHT);
        EXPECT_EQ(focus(), "chest_1_move");
        tap(GLFW_GAMEPAD_BUTTON_DPAD_DOWN);
        EXPECT_EQ(focus(), "chest_5_move");
        tap(GLFW_GAMEPAD_BUTTON_DPAD_LEFT);
        EXPECT_EQ(focus(), "chest_4_move");
        tap(GLFW_GAMEPAD_BUTTON_DPAD_UP);
        EXPECT_EQ(focus(), "chest_0_move");
        // The page tells pad players that the right bumper changes the side.
        tap(GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER);
        EXPECT_EQ(focus(), "pack_0_move");
        tap(GLFW_GAMEPAD_BUTTON_DPAD_RIGHT);
        EXPECT_EQ(focus(), "pack_1_move");
        backend.state.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = GLFW_PRESS;
        frame();
        tap(GLFW_GAMEPAD_BUTTON_B);
        backend.state.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = GLFW_RELEASE;
        frame();
        EXPECT_EQ(pad.Tool(), PadTool::Hands);
        EXPECT_EQ(app.hud.containerOpen, 0u);
        game_state->containerScreen.Leave(hands);
        requests.clear();
        const auto host_drop = [&](int action) {
            DropKey(action);
            return host->Commands().TakeSeedDrops() == 1;
        };
        EXPECT_FALSE(host_drop(GLFW_RELEASE));
        EXPECT_TRUE(host_drop(GLFW_PRESS));
        EXPECT_FALSE(host_drop(GLFW_RELEASE));
    }
    bindings.localBody = nullptr;
}

TEST_F(HudKeyboardTest, AContainerTakesTheInputAndEscapeGivesItBack) {
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    Luminumbra::Client::App::SetContainerOpen(context.window(), 3);
    ui->Update();
    ASSERT_NE(FindDocumentByBodyId(ui->GetContext(), "container"), nullptr);
    EXPECT_FALSE(router.GameplayAllowed());
    EXPECT_FALSE(app.hud.paused) << "the world goes on";
    EXPECT_FALSE(SampleDrop(GLFW_PRESS));

    Luminumbra::Client::App::key_callback(context.window(), GLFW_KEY_ESCAPE, 0, GLFW_PRESS, 0);
    ui->Update();
    EXPECT_EQ(app.hud.containerOpen, 0u);
    EXPECT_FALSE(app.hud.paused);
    EXPECT_NE(ui->GetContext()->GetDocument("hud"), nullptr);
    EXPECT_FALSE(SampleDrop(GLFW_RELEASE));
    EXPECT_TRUE(SampleDrop(GLFW_PRESS));
}

TEST(ContainerPageTest, ShowsTheContentsAndItsButtonsSayWhichPlaceWasMeant) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    namespace UI = Luminumbra::Client::UI;
    std::vector<std::string> clicks;
    for (const char* name :
         {"container.move", "container.eat", "container.take_all", "container.close"})
        (void)ui.Actions().Set(UI::ActionKey<UI::ButtonCallback>{name},
                               [&clicks, name](const UI::ButtonEvent& event) {
                                   clicks.push_back(std::string(name) + "=" + event.value);
                               });
    ui.Init(context.window(), nullptr);
    ui.RequestLoadDocument("container.rml");
    ui.Update();
    auto* page = FindDocumentByBodyId(ui.GetContext(), "container");
    ASSERT_NE(page, nullptr);
    EXPECT_FALSE(Shown(page, "notification"));
    ui.ShowMessage("Your pack is full.");
    EXPECT_TRUE(Shown(page, "notification"));
    auto* message = page->GetElementById("notification_text");
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetInnerRML(), "Your pack is full.");

    UI::ContainerView view;
    view.title = "Chest";
    view.rows.resize(8);
    view.rows[1] = {.name = "<b>Log</b>",
                    .count = 2,
                    .item = 7,
                    .picture = "item-shape-log",
                    .shape = "item-log",
                    .can_move = true};
    view.pack.resize(12);
    view.pack[3] = {.name = "Berries",
                    .count = 9,
                    .item = 8,
                    .picture = "item-shape-berries",
                    .shape = "item-berries",
                    .can_move = true,
                    .can_eat = true,
                    .lit = true};
    UI::DrawContainer(*page, view);
    EXPECT_TRUE(Shown(page, "container_chest"));
    EXPECT_TRUE(Shown(page, "chest_7"));
    EXPECT_FALSE(Shown(page, "chest_8"));
    EXPECT_TRUE(Shown(page, "pack_11"));
    EXPECT_TRUE(Shown(page, "hand_0"));
    Rml::ElementList bold;
    page->GetElementById("chest_1_name")->GetElementsByTagName(bold, "b");
    EXPECT_TRUE(bold.empty()) << "names stay text";
    EXPECT_TRUE(Shown(page, "chest_1_picture"));
    EXPECT_FALSE(Shown(page, "chest_2_picture"));
    EXPECT_TRUE(Shown(page, "pack_3_eat"));
    EXPECT_FALSE(Shown(page, "pack_4_eat"));
    EXPECT_TRUE(page->GetElementById("pack_3_move")->IsClassSet("slot-lit"));
    EXPECT_TRUE(page->GetElementById("container_take_all")->HasAttribute("disabled"));

    page->GetElementById("chest_1_move")->Click();
    page->GetElementById("pack_3_eat")->Click();
    page->GetElementById("container_take_all")->Click();
    view.can_take_all = true;
    UI::DrawContainer(*page, view);
    page->GetElementById("container_take_all")->Click();
    page->GetElementById("container_close")->Click();
    EXPECT_EQ(clicks,
              (std::vector<std::string>{"container.move=chest:1",
                                        "container.eat=3",
                                        "container.take_all=",
                                        "container.close="}));

    view = {.pack = view.pack};
    UI::DrawContainer(*page, view);
    EXPECT_FALSE(Shown(page, "container_chest")) << "only the pack";
    EXPECT_FALSE(Shown(page, "container_take_all"));
    EXPECT_TRUE(Shown(page, "pack_0"));
    ui.Shutdown();
}

TEST(ContainerPageTest, KeysAndTheMouseReachEveryPlace) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    float scale = 1;
    Luminumbra::Client::SettingsBridge settings;
    settings.GetUiScale = [&scale] {
        return scale;
    };
    ui.SetSettingsBridge(settings);
    ui.Init(context.window(), nullptr);
    ui.RequestLoadDocument("container.rml");
    ui.Update();
    auto* rml = ui.GetContext();
    auto* page = FindDocumentByBodyId(rml, "container");
    ASSERT_NE(page, nullptr);

    namespace UI = Luminumbra::Client::UI;
    const auto text = [](const UI::ItemSpot& spot) {
        constexpr const char* kNames[] = {"chest", "pack", "hand"};
        return std::string(kNames[static_cast<std::size_t>(spot.side)]) + ":" +
               std::to_string(spot.slot);
    };
    std::vector<std::string> done;
    UI::ContainerView view;
    view.title = "Chest";
    view.rows.resize(8);
    view.rows[0] = {.name = "Log", .count = 2, .picture = "item-shape-log", .can_move = true};
    view.pack.resize(12);
    UI::DrawContainer(*page, view);
    UI::BindContainer(
        *page,
        {.drop = [&](UI::ItemSpot from,
                     UI::ItemSpot to) { done.push_back("drop " + text(from) + " " + text(to)); },
         .hold = [&](UI::ItemSpot from) { done.push_back("hold " + text(from)); },
         .eat = [&](UI::ItemSpot from) { done.push_back("eat " + text(from)); },
         .take_all =
             [&] {
                 done.emplace_back("all");
             }});
    ui.Update();
    const auto focus = [&] {
        const auto* element = rml->GetFocusElement();
        return element ? element->GetId() : std::string();
    };
    const auto press = [&](int key) {
        Luminumbra::Client::Rml_UIManager::KeyCallback(context.window(), key, 0, GLFW_PRESS, 0);
        Luminumbra::Client::Rml_UIManager::KeyCallback(context.window(), key, 0, GLFW_RELEASE, 0);
        ui.Update();
    };
    const auto middle = [&](const char* id) {
        auto* element = page->GetElementById(id);
        return Rml::Vector2i(element->GetAbsoluteOffset(Rml::BoxArea::Border) +
                             element->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f);
    };
    const auto drag = [&](const char* from, const char* to) {
        page->GetElementById(from)->ScrollIntoView(false);
        ui.Update();
        const auto start = middle(from);
        const auto end = middle(to);
        rml->ProcessMouseMove(start.x, start.y, 0);
        rml->ProcessMouseButtonDown(0, 0);
        rml->ProcessMouseMove((start.x + end.x) / 2, (start.y + end.y) / 2, 0);
        ui.Update();
        rml->ProcessMouseMove(end.x, end.y, 0);
        ui.Update();
        rml->ProcessMouseButtonUp(0, 0);
        ui.Update();
    };
    const auto place = [&](const std::string& id) {
        return page->GetElementById(id)->GetAbsoluteOffset(Rml::BoxArea::Border);
    };
    // The D-pad sends the arrow keys; see UiNavigationKeys.
    const std::array sizes{
        Rml::Vector2i(800, 600), Rml::Vector2i(1920, 1080), Rml::Vector2i(3440, 1440)};
    EXPECT_EQ(focus(), "chest_0_move") << "the page opens on the first place";
    for (const auto size : sizes) {
        for (const float wanted : {.5f, 1.f, 1.5f, 2.5f}) {
            SCOPED_TRACE(std::to_string(size.x) + " wide, interface size " +
                         std::to_string(wanted));
            scale = wanted;
            glfwSetWindowSize(context.window(), size.x, size.y);
            ui.Update();
            ui.Update();
            done.clear();
            auto* panel = page->GetElementById("container_chest");
            SCOPED_TRACE("page " +
                         std::to_string(panel->GetParentNode()->GetParentNode()->GetClientWidth()) +
                         ", one grid's panel " + std::to_string(panel->GetClientWidth()) +
                         ", places " +
                         std::to_string(page->GetElementById("container_slots")->GetClientWidth()));
            // Two grids next to each other, each with four places in a row.
            for (const std::string side : {"chest_", "pack_"}) {
                const auto first = place(side + "0");
                for (int slot = 1; slot < 8; ++slot) {
                    const auto at = place(side + std::to_string(slot));
                    EXPECT_NEAR(at.y, slot < 4 ? first.y : place(side + "4").y, 1) << side << slot;
                    EXPECT_GT(at.x, slot % 4 ? place(side + std::to_string(slot - 1)).x : 0);
                }
                EXPECT_GT(place(side + "4").y, first.y);
            }
            EXPECT_GT(place("pack_0").x, place("chest_3").x);
            const auto end = page->GetElementById("container_pack");
            ASSERT_NE(end, nullptr);
            EXPECT_LE(end->GetAbsoluteOffset(Rml::BoxArea::Border).x + end->GetOffsetWidth(),
                      static_cast<float>(size.x) + 1);
            // Whatever does not fit can be scrolled to, and nothing is cut off.
            std::vector<std::string> buttons{
                "hand_0_move", "container_take_all", "container_close"};
            for (int slot = 0; slot < 8; ++slot)
                buttons.push_back("chest_" + std::to_string(slot) + "_move");
            for (int slot = 0; slot < 12; ++slot)
                buttons.push_back("pack_" + std::to_string(slot) + "_move");
            for (const auto& id : buttons) {
                auto* button = page->GetElementById(id);
                ASSERT_NE(button, nullptr) << id;
                button->ScrollIntoView(false);
                ui.Update();
                const auto from = button->GetAbsoluteOffset(Rml::BoxArea::Border);
                const auto extent = button->GetBox().GetSize(Rml::BoxArea::Border);
                EXPECT_GT(extent.x, 24) << id;
                for (auto* box = button->GetParentNode(); box; box = box->GetParentNode()) {
                    if (box != page &&
                        box->GetComputedValues().overflow_y() == Rml::Style::Overflow::Visible)
                        continue;
                    const auto corner = box->GetAbsoluteOffset(Rml::BoxArea::Padding);
                    EXPECT_GE(from.x, corner.x - 1) << id;
                    EXPECT_GE(from.y, corner.y - 1) << id;
                    EXPECT_LE(from.x + extent.x, corner.x + box->GetClientWidth() + 1) << id;
                    EXPECT_LE(from.y + extent.y, corner.y + box->GetClientHeight() + 1) << id;
                    if (box == page)
                        break;
                }
            }
            auto* start = page->GetElementById("chest_0_move");
            start->ScrollIntoView(false);
            // The drags at the size before this one moved the focus.
            ASSERT_TRUE(start->Focus());
            ui.Update();
            EXPECT_EQ(focus(), "chest_0_move");
            press(GLFW_KEY_RIGHT);
            EXPECT_EQ(focus(), "chest_1_move");
            press(GLFW_KEY_LEFT);
            press(GLFW_KEY_DOWN);
            EXPECT_EQ(focus(), "chest_4_move") << "one row down in a grid of four";
            press(GLFW_KEY_UP);
            EXPECT_EQ(focus(), "chest_0_move");
            press(GLFW_KEY_H);
            press(GLFW_KEY_X);
            press(GLFW_KEY_TAB);
            EXPECT_EQ(focus(), "pack_0_move");
            press(GLFW_KEY_E);
            press(GLFW_KEY_TAB);
            EXPECT_EQ(focus(), "chest_0_move");
            EXPECT_EQ(done, (std::vector<std::string>{"hold chest:0", "all", "eat pack:0"}));

            done.clear();
            drag("chest_0_move", "pack_5_move");
            drag("chest_0_move", "hand_0_move");
            drag("chest_1_move", "pack_5_move"); // nothing lies there
            EXPECT_EQ(done,
                      (std::vector<std::string>{"drop chest:0 pack:5", "drop chest:0 hand:0"}));
        }
    }
    ui.Shutdown();
}

TEST(PlayTogetherPageTest, ShowsWhatIsHappeningAndKeepsNamesAsText) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ui.RequestLoadDocument("play_together.rml");
    ui.Update();
    auto* page = FindDocumentByBodyId(ui.GetContext(), "play_together");
    ASSERT_NE(page, nullptr);

    Luminumbra::Client::UI::PlayTogetherView view;
    view.servers = {{"10.0.0.2:1", "<button>x</button>", "1 of 4 players", true},
                    {"10.0.0.3:1", "Old", "Other game version", false}};
    Luminumbra::Client::UI::DrawPlayTogether(*page, view);
    EXPECT_FALSE(Shown(page, "together_status"));
    EXPECT_FALSE(Shown(page, "together_cancel"));
    EXPECT_TRUE(Shown(page, "together_server_1"));
    EXPECT_FALSE(Shown(page, "together_server_2"));
    Rml::ElementList buttons;
    page->GetElementById("together_server_0_name")->GetElementsByTagName(buttons, "button");
    EXPECT_TRUE(buttons.empty());
    EXPECT_FALSE(page->GetElementById("together_server_0_go")->HasAttribute("disabled"));
    EXPECT_TRUE(page->GetElementById("together_server_1_go")->HasAttribute("disabled"));

    view.busy = true;
    view.activity = "Receiving the world";
    view.progress = 0.25f;
    Luminumbra::Client::UI::DrawPlayTogether(*page, view);
    EXPECT_TRUE(Shown(page, "together_activity"));
    EXPECT_TRUE(Shown(page, "together_progress"));
    EXPECT_TRUE(Shown(page, "together_cancel"));
    EXPECT_TRUE(page->GetElementById("together_server_0_go")->HasAttribute("disabled"));

    view = {};
    view.notice = "The host does not remember you.";
    view.can_join_as_new = true;
    Luminumbra::Client::UI::DrawPlayTogether(*page, view);
    EXPECT_TRUE(Shown(page, "together_notice"));
    EXPECT_TRUE(Shown(page, "together_as_new"));
    EXPECT_FALSE(Shown(page, "together_progress"));
    EXPECT_FALSE(Shown(page, "together_server_0"));
    ui.Shutdown();
}

TEST(PlayTogetherPageTest, MainMenuOffersItOnlyWhenSwitchedOn) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ui.RequestLoadDocument("main_menu.rml");
    ui.Update();
    auto* menu = FindDocumentByBodyId(ui.GetContext(), "main_menu");
    ASSERT_NE(menu, nullptr);
    auto* entry = menu->GetElementById("play_together_btn");
    ASSERT_NE(entry, nullptr);
    EXPECT_FALSE(entry->IsVisible());

    {
        Luminumbra::Client::PlayTogetherConfig config;
        config.directory = fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "play_together_page";
        Luminumbra::Client::PlayTogether play(std::move(config));
        Luminumbra::Net::ServerBrowser browser;
        Luminumbra::Client::PlayTogetherMenu together(play, browser, ui, {});
        together.Update();
        ui.Update();
        EXPECT_TRUE(entry->IsVisible());

        ui.PushScreen("play_together.rml");
        ui.Update();
        together.Update();
        auto* page = FindDocumentByBodyId(ui.GetContext(), "play_together");
        ASSERT_NE(page, nullptr);
        // A world without a name is refused with a reason.
        auto* name = dynamic_cast<Rml::ElementFormControl*>(page->GetElementById("together_name"));
        ASSERT_NE(name, nullptr);
        name->SetValue("");
        page->GetElementById("together_host")->Click();
        together.Update();
        EXPECT_FALSE(play.Busy());
        EXPECT_TRUE(Shown(page, "together_notice"));

        // Discovery stops with the page.
        ui.RequestLoadDocument("main_menu.rml");
        ui.Update();
        together.Update();
        EXPECT_FALSE(browser.Running());
    }
    ui.Shutdown();
}

TEST(PlayTogetherPageTest, ServerRowsSayWhyTheyCannotBeJoined) {
    using namespace Luminumbra;
    Net::BrowserServer server;
    server.server.endpoint = "192.168.1.20:24642";
    auto row = Client::DescribeServer(server);
    EXPECT_FALSE(row.enabled);
    EXPECT_EQ(row.name, server.server.endpoint);

    server.server.name = "Host";
    server.server.world = "Valley";
    server.server.players = 2;
    server.server.max_players = 2;
    server.full = true;
    server.server.identity.protocol_version = Net::kSessionDiscoveryProtocol;
    row = Client::DescribeServer(server);
    EXPECT_TRUE(row.enabled) << "a full world still takes back its own players";
    EXPECT_EQ(row.name, "Valley");
    EXPECT_EQ(row.detail, "2 of 2 players, full");

    server.server.identity.protocol_version = Net::kSessionDiscoveryProtocol - 1;
    row = Client::DescribeServer(server);
    EXPECT_FALSE(row.enabled);
    EXPECT_EQ(row.detail, "Other game version");
}

TEST(UiPageLoadTest, SavedWorldSelectionUsesRealIdsAndReportsRefusals) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    Luminumbra::Persistence::SavedWorldCatalog catalog;
    std::string loaded;
    int enumerations = 0;
    ui.SetSavedWorldList([&]() {
        ++enumerations;
        return catalog;
    });
    ui.SetLoadWorldCallback([&](const std::string& id) { loaded = id; });
    auto open = [&]() {
        ui.RequestLoadDocument("world_selection.rml");
        ui.Update();
        auto* document = FindDocumentByBodyId(ui.GetContext(), "world_selection");
        AwaitWorldCatalog(ui, document);
        return document;
    };
    auto* doc = open();
    ASSERT_NE(doc, nullptr);
    EXPECT_FALSE(doc->GetElementById("no_worlds")->IsClassSet("hidden"));
    EXPECT_EQ(doc->GetElementById("world_list_items")->GetNumChildren(), 0);
    EXPECT_TRUE(doc->GetElementById("load_selected_btn")->HasAttribute("disabled"));

    Luminumbra::Persistence::SavedWorld current;
    current.metadata.worldId = "world_real_123";
    current.metadata.name = "My <button id='injected'> world & sky";
    current.metadata.seed = "424242";
    current.metadata.worldType = "default";
    catalog.worlds.push_back(current);
    current.metadata.worldId = "world_obsolete";
    current.error = "This world predates the v0.3.0 format and cannot be opened.";
    catalog.worlds.push_back(current);
    ui.RequestLoadDocument("main_menu.rml");
    ui.Update();
    doc = open();
    ASSERT_NE(doc, nullptr);
    EXPECT_EQ(enumerations, 2);
    EXPECT_TRUE(doc->GetElementById("no_worlds")->IsClassSet("hidden"));
    auto* items = doc->GetElementById("world_list_items");
    ASSERT_EQ(items->GetNumChildren(), 2);
    auto* card = items->GetChild(0);
    auto* description = card->GetChild(1);
    ASSERT_NE(description, nullptr);
    EXPECT_NE(description->GetInnerRML().find("424242"), std::string::npos);
    EXPECT_LE(description->GetAbsoluteOffset().y + description->GetClientHeight(),
              card->GetAbsoluteOffset().y + card->GetClientHeight());
    EXPECT_EQ(doc->GetElementById("injected"), nullptr);
    auto* load = doc->GetElementById("load_selected_btn");
    EXPECT_FALSE(load->IsClassSet("hidden"));
    items->GetChild(0)->DispatchEvent("click", {});
    EXPECT_FALSE(load->HasAttribute("disabled"));
    load->DispatchEvent("click", {});
    EXPECT_EQ(loaded, "world_real_123");
    loaded.clear();
    items->GetChild(1)->DispatchEvent("click", {});
    EXPECT_TRUE(load->HasAttribute("disabled"));
    load->DispatchEvent("click", {});
    EXPECT_TRUE(loaded.empty());
    EXPECT_FALSE(doc->GetElementById("notification")->IsClassSet("hidden"));
    EXPECT_NE(doc->GetElementById("notification_text")->GetInnerRML().find("predates"),
              std::string::npos);

    ui.ShowMessage("Could not open <missing> save.");
    EXPECT_EQ(doc->GetElementById("missing"), nullptr);
    catalog.worlds.clear();
    catalog.error = "Saved worlds unavailable: access denied.";
    ui.RequestLoadDocument("main_menu.rml");
    ui.Update();
    doc = open();
    ASSERT_NE(doc, nullptr);
    EXPECT_TRUE(doc->GetElementById("no_worlds")->IsClassSet("hidden"));
    EXPECT_FALSE(doc->GetElementById("world_list_status")->IsClassSet("hidden"));
    ui.Shutdown();
}

TEST(UiPageLoadTest, PendingWorldValidationAllowsNavigationAndCannotPublishAfterReopening) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    std::promise<std::thread::id> started;
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    int loads = 0;
    ui.SetLoadWorldCallback([&](const std::string&) { ++loads; });
    ui.SetSavedWorldList([&](const std::stop_token& stop) {
        started.set_value(std::this_thread::get_id());
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        wake.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
        Luminumbra::Persistence::SavedWorldCatalog obsolete;
        obsolete.error = "obsolete scan result";
        return obsolete;
    });
    ui.RequestLoadDocument("world_selection.rml");
    ui.Update();
    auto* document = FindDocumentByBodyId(ui.GetContext(), "world_selection");
    ASSERT_NE(document, nullptr);
    auto thread = started.get_future();
    ASSERT_EQ(thread.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_NE(thread.get(), std::this_thread::get_id());
    EXPECT_TRUE(document->HasAttribute("data-worlds-pending"));
    EXPECT_TRUE(document->GetElementById("no_worlds")->IsClassSet("hidden"));
    EXPECT_FALSE(document->GetElementById("world_list_status")->IsClassSet("hidden"));
    auto* load = document->GetElementById("load_selected_btn");
    ASSERT_NE(load, nullptr);
    EXPECT_TRUE(load->HasAttribute("disabled"));
    load->DispatchEvent("click", {});
    EXPECT_EQ(loads, 0);
    document->GetElementById("back_btn")->DispatchEvent("click", {});
    ui.Update();
    ASSERT_NE(FindDocumentByBodyId(ui.GetContext(), "main_menu"), nullptr);
    ui.SetSavedWorldList([](const std::stop_token&) {
        Luminumbra::Persistence::SavedWorldCatalog latest;
        Luminumbra::Persistence::SavedWorld world;
        world.metadata.worldId = "latest";
        world.metadata.name = "Latest world";
        latest.worlds.push_back(world);
        return latest;
    });
    ui.RequestLoadDocument("world_selection.rml");
    ui.Update();
    document = FindDocumentByBodyId(ui.GetContext(), "world_selection");
    AwaitWorldCatalog(ui, document);
    ASSERT_NE(document, nullptr);
    EXPECT_TRUE(document->GetElementById("world_list_status")->IsClassSet("hidden"));
    auto* items = document->GetElementById("world_list_items");
    ASSERT_EQ(items->GetNumChildren(), 1);
    EXPECT_EQ(items->GetChild(0)->GetAttribute<Rml::String>("data-world-id", ""), "latest");
    ui.Shutdown();
}

TEST(UiPageLoadTest, ShutdownDrainsAndReleasesMountedScreenProviders) {
    using namespace Luminumbra::Client;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RmlUiManager ui(SourceRoot().string());
    ASSERT_TRUE(App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);
    auto provider = std::make_shared<std::promise<void>>();
    auto started = provider->get_future();
    const std::weak_ptr<std::promise<void>> lifetime = provider;
    ASSERT_TRUE(ui.Actions().Register(
        GameUi::kListWorlds, [signal = std::move(provider)](std::stop_token stop) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            signal->set_value();
            wake.wait_for(lock, std::move(stop), std::chrono::seconds(5), [] { return false; });
            return Luminumbra::Persistence::SavedWorldCatalog{};
        }));
    ui.RequestLoadDocument("world_selection.rml");
    ui.Update();
    EXPECT_EQ(started.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_FALSE(lifetime.expired());
    ui.Shutdown();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_FALSE(ui.Actions().Find(GameUi::kListWorlds));
    EXPECT_TRUE(ui.Screens().List().empty());
}

TEST(UiPageLoadTest, CreationCanScrollToItsActionAtSmallWindowSizes) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ui.RequestLoadDocument("world_creation.rml");
    ui.Update();
    auto* doc = FindDocumentByBodyId(ui.GetContext(), "world_creation");
    ASSERT_NE(doc, nullptr);
    auto* create = doc->GetElementById("create_btn");
    ASSERT_NE(create, nullptr);
    for (const auto size : {Rml::Vector2i(800, 600), Rml::Vector2i(1280, 720)}) {
        glfwSetWindowSize(context.window(), size.x, size.y);
        ui.Update();
        create->ScrollIntoView(false);
        ui.Update();
        const auto pos = create->GetAbsoluteOffset(Rml::BoxArea::Border);
        EXPECT_GE(pos.x, 0.0f);
        EXPECT_GE(pos.y, 0.0f);
        EXPECT_LE(pos.x + create->GetClientWidth(), static_cast<float>(size.x));
        EXPECT_LE(pos.y + create->GetClientHeight(), static_cast<float>(size.y));
        EXPECT_GT(create->GetClientWidth(), 100.0f);
        auto* name = doc->GetElementById("world_name");
        EXPECT_GT(name->GetClientWidth(), 200.0f);
    }
    ui.Shutdown();
}

namespace {

std::string InnerText(Rml::ElementDocument* doc, const char* id) {
    auto* element = doc->GetElementById(id);
    return element ? element->GetInnerRML() : std::string("missing ") + id;
}

} // namespace

TEST(UiPageLoadTest, CreationShowsOneCharacterAtATimeAndKeepsTheOneShown) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    std::vector<std::string> chosen;
    std::vector<std::string> created;
    ui.SetCharacterChoice(
        [] { return Luminumbra::Client::UI::CharacterOptions{{"lowhead", "dipsnout"}, "lowhead"}; },
        [&chosen](const std::string& id) {
            chosen.push_back(id);
            return true;
        });
    ui.SetWorldCreationCallback([&created](const std::string& name,
                                           const std::string&,
                                           const std::string&,
                                           const std::vector<Luminumbra::Client::WorldGenParam>&) {
        created.push_back(name);
    });
    ui.RequestLoadDocument("world_creation.rml");
    ui.Update();
    auto* doc = FindDocumentByBodyId(ui.GetContext(), "world_creation");
    ASSERT_NE(doc, nullptr);
    EXPECT_FALSE(doc->GetElementById("character_group")->IsClassSet("hidden"));
    EXPECT_EQ(InnerText(doc, "character_name"), "Lowhead");

    // A click on an arrow, then each key a keyboard or a pad gives while an arrow has the focus.
    doc->GetElementById("character_next")->Click();
    EXPECT_EQ(InnerText(doc, "character_name"), "Dipsnout");
    doc->GetElementById("character_next")->Focus();
    ui.KeyCallback(context.window(), GLFW_KEY_RIGHT, 0, GLFW_PRESS, 0);
    ui.KeyCallback(context.window(), GLFW_KEY_RIGHT, 0, GLFW_RELEASE, 0);
    EXPECT_EQ(InnerText(doc, "character_name"), "Lowhead");
    ui.KeyCallback(context.window(), GLFW_KEY_LEFT, 0, GLFW_PRESS, 0);
    ui.KeyCallback(context.window(), GLFW_KEY_LEFT, 0, GLFW_RELEASE, 0);
    EXPECT_EQ(InnerText(doc, "character_name"), "Dipsnout");

    // The arrows of a text field stay with the text field.
    doc->GetElementById("world_name")->Focus();
    ui.KeyCallback(context.window(), GLFW_KEY_LEFT, 0, GLFW_PRESS, 0);
    ui.KeyCallback(context.window(), GLFW_KEY_LEFT, 0, GLFW_RELEASE, 0);
    EXPECT_EQ(InnerText(doc, "character_name"), "Dipsnout");

    // Nothing is kept until the world is made, and then the shown one is.
    EXPECT_TRUE(chosen.empty());
    doc->GetElementById("create_btn")->Click();
    EXPECT_EQ(chosen, std::vector<std::string>{"dipsnout"});
    EXPECT_EQ(created.size(), 1u);
    ui.Shutdown();
}

static void ExpectCharacterGroupFor(bool any) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ui.SetCharacterChoice(
        [any] {
            return Luminumbra::Client::UI::CharacterOptions{
                any ? std::vector<std::string>{"lowhead"} : std::vector<std::string>{}, "lowhead"};
        },
        [](const std::string&) { return true; });
    ui.RequestLoadDocument("world_creation.rml");
    ui.Update();
    auto* doc = FindDocumentByBodyId(ui.GetContext(), "world_creation");
    ASSERT_NE(doc, nullptr);
    EXPECT_EQ(doc->GetElementById("character_group")->IsClassSet("hidden"), !any);
    EXPECT_TRUE(doc->GetElementById("character_prev")->IsClassSet("hidden"));
    EXPECT_TRUE(doc->GetElementById("character_next")->IsClassSet("hidden"));
    ui.Shutdown();
}

TEST(UiPageLoadTest, CreationHidesTheCharacterArrowsWithOneRace) {
    ExpectCharacterGroupFor(true);
}

TEST(UiPageLoadTest, CreationHidesTheCharacterGroupWithNoRace) {
    ExpectCharacterGroupFor(false);
}

TEST(UiPageLoadTest, NestedBackAndEscapeRestorePauseFocus) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    const char* const button = "settings_btn";
    for (const bool escape : {false, true}) {
        ui.RequestLoadDocument("pause.rml");
        ui.Update();
        auto* pause = ui.GetContext()->GetDocument("pause");
        ASSERT_NE(pause, nullptr);
        pause->GetElementById(button)->Click();
        ui.Update();
        auto* child = ui.GetContext()->GetDocument("settings");
        ASSERT_NE(child, nullptr);
        if (escape)
            ui.KeyCallback(context.window(), GLFW_KEY_ESCAPE, 0, GLFW_PRESS, 0);
        else
            child->GetElementById("back_btn")->Click();
        ui.Update();
        pause = ui.GetContext()->GetDocument("pause");
        EXPECT_NE(pause, nullptr);
        if (pause) {
            EXPECT_EQ(ui.GetContext()->GetFocusElement(), pause->GetElementById(button));
        }
    }
    ui.Shutdown();
}

TEST(UiPageLoadTest, DefaultsRevertAndApplyAdvanceCheckpoint) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    float fov = 83;
    bool save = false;
    Luminumbra::Client::SettingsBridge bridge;
    bridge.GetFov = [&] {
        return fov;
    };
    bridge.SetFov = [&](float next) {
        fov = next;
    };
    bridge.Save = [&] {
        return save;
    };
    ui.SetSettingsBridge(std::move(bridge));
    ui.RequestLoadDocument("settings.rml");
    ui.Update();
    auto* doc = ui.GetContext()->GetDocument("settings");
    ASSERT_NE(doc, nullptr);
    auto* defaults = doc->GetElementById("settings_defaults");
    auto* revert = doc->GetElementById("settings_revert");
    ASSERT_TRUE(defaults && revert);
    defaults->Click();
    EXPECT_EQ(fov, 45);
    doc->GetElementById("apply_settings_btn")->Click();
    revert->Click();
    EXPECT_EQ(fov, 83);
    defaults->Click();
    save = true;
    doc->GetElementById("apply_settings_btn")->Click();
    fov = 90;
    revert->Click();
    EXPECT_EQ(fov, 45);
    ui.Shutdown();
}

TEST(UiPageLoadTest, EveryControlAndHostedElementRegistered) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    for (const std::string id : {"settings", "hud"}) {
        ui.RequestLoadDocument(id + ".rml");
        ui.Update();
        auto* doc = ui.GetContext()->GetDocument(id);
        const auto* def = ui.Screens().Find(id + ".rml");
        ASSERT_TRUE(doc && def);
        std::set<std::string> known(def->elements.begin(), def->elements.end());
        EXPECT_EQ(known.size(), def->elements.size());
        for (const auto& p : def->parameters) {
            EXPECT_TRUE(known.insert(p.id).second);
            known.insert("tab_" + p.page);
        }
        for (const auto& name : known) {
            EXPECT_NE(doc->GetElementById(name), nullptr) << name;
            if (id == "hud") {
                EXPECT_NE(ui.HostedElement(name), nullptr) << name;
            }
        }
        EXPECT_EQ(ui.HostedElement("unknown"), nullptr);
        if (id == "settings") {
            std::set<std::string> seen;
            for (auto tag : {"button", "input", "select"}) {
                Rml::ElementList controls;
                doc->GetElementsByTagName(controls, tag);
                for (auto* control : controls) {
                    const auto& name = control->GetId();
                    EXPECT_TRUE(known.contains(name)) << name;
                    EXPECT_TRUE(seen.insert(name).second) << name;
                }
            }
            Rml::ElementList bindings;
            doc->GetElementsByClassName(bindings, "keybind-rebind");
            for (auto* row : bindings) {
                EXPECT_TRUE(
                    known.contains("kb_" + row->GetAttribute<Rml::String>("data-action", "")));
            }
        }
    }
    ui.Shutdown();
}
