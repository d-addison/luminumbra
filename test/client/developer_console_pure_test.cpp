#include "app/DeveloperKeyDispatch.h"
#include "app/DeveloperUiPolicy.h"
#include "app/GameplayBindingCapture.h"
#include "app/MenuPreviewInput.h"
#include "app/RegisterDeveloperWidgets.h"
#include "app/UiInputRouter.h"
#include "core/Behavior.h"
#include "core/Crc32.h"
#include "core/LogDispatcherSink.h"
#include "debug/DeveloperConsole.h"
#include "input/PlayerKeyScopes.h"

#if defined(GLFW_VERSION_MAJOR) || defined(GLFW_KEY_SPACE)
#error "developer_console_pure_test must not depend on GLFW headers"
#endif

#include <spdlog/logger.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace Luminumbra::Client::Debug;
using namespace Luminumbra::Client::App;

namespace {
struct ConsoleFixture : testing::Test {
    DeveloperConsole console;
    int effects = 0;
    int saves = 0;
    bool save_ok = true;
    std::string last_effect;
    CommandArguments last_arguments;
    void SetUp() override {
        DeveloperHost host;
        host.renderer_available = [] {
            return Availability{};
        };
        host.shader_names = [] {
            return std::vector<std::string>{"all", "terrain"};
        };
        host.execute = [&](const std::string& name, const CommandArguments& args) {
            ++effects;
            last_effect = name;
            last_arguments = args;
            return CommandResult{};
        };
        host.save = [&] {
            ++saves;
            return save_ok;
        };
        console.Initialize(std::move(host));
    }
};

TEST_F(ConsoleFixture, CompleteInventoryDefaultsBindingsAndUnavailableRows) {
    const std::vector<std::string> ids{"perf.hud",           "perf.gpu",
                                       "render.shaders",     "shader.reload",
                                       "render.debug_views", "render.wireframe",
                                       "world.generation",   "client.settings",
                                       "runtime.time",       "runtime.time_indicator",
                                       "player.state",       "farm.debug",
                                       "world.regions",      "world.creature_labels",
                                       "ui.data_stream",     "ui.debugger",
                                       "console.help",       "assets.models",
                                       "assets.animations",  "assets.materials",
                                       "assets.kits",        "render.environment",
                                       "system.config"};
    const auto& defs = console.Widgets().List();
    ASSERT_EQ(defs.size(), ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        EXPECT_EQ(defs[i].id, ids[i]);
        EXPECT_EQ(defs[i].persistence_key, ids[i]);
        EXPECT_EQ(console.Widgets().Visible(ids[i]),
                  ids[i] == "perf.hud" || ids[i] == "runtime.time_indicator");
        ASSERT_TRUE(defs[i].available);
        EXPECT_FALSE(defs[i].description.empty());
        if (ids[i] != "console.help" && ids[i] != "shader.reload") {
            EXPECT_FALSE(defs[i].available().available);
            EXPECT_FALSE(defs[i].available().reason.empty());
        }
    }
    EXPECT_EQ(console.Bindings().Get("console.toggle"), (KeyChord{290, 0}));
    EXPECT_EQ(console.Bindings().Get("perf.gpu"), (KeyChord{292, 0}));
    EXPECT_EQ(console.Bindings().Get("render.shaders"), (KeyChord{299, 0}));
    EXPECT_EQ(console.Bindings().Get("world.generation"), (KeyChord{296, 0}));
    EXPECT_EQ(console.Bindings().Get("client.settings"), (KeyChord{297, 0}));
    EXPECT_EQ(console.Bindings().Get("shader.reload"), (KeyChord{294, 0}));
    EXPECT_EQ(console.Bindings().Get("render.debug-cycle"), (KeyChord{295, 0}));
    EXPECT_EQ(console.Bindings().Get("render.wireframe-toggle"), (KeyChord{298, 0}));
    EXPECT_EQ(console.Bindings().Get("time.slower"), (KeyChord{91, 0}));
    EXPECT_EQ(console.Bindings().Get("time.faster"), (KeyChord{93, 0}));
    EXPECT_EQ(console.Bindings().Get("time.reset"), (KeyChord{92, 0}));
    EXPECT_FALSE(console.Bindings().Get("perf.hud"));
    EXPECT_FALSE(console.HasInteraction());
    EXPECT_TRUE(console.Submit("widgets").message.find("ui.debugger") != std::string::npos);
}

TEST(DeveloperWidgets, ModuleQuotaRejectsBindingsAtomically) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    WidgetDef def;
    def.id = "game";
    EXPECT_FALSE(widgets.RegisterForModule("", def));
    for (std::size_t i = 0; i < DeveloperWidgetRegistry::kModuleQuota; ++i) {
        def.id = "game." + std::to_string(i);
        ASSERT_TRUE(widgets.RegisterForModule("game", def));
    }
    def.id = "overflow";
    def.shortcuts = {{"custom.effect", KeyChord{300, 0}}};
    EXPECT_FALSE(widgets.RegisterForModule("game", def));
    EXPECT_FALSE(bindings.Contains("custom.effect"));
    ASSERT_TRUE(widgets.RegisterForModule("other", def));
    EXPECT_TRUE(bindings.Contains("custom.effect"));
    EXPECT_TRUE(widgets.UnregisterModule("game"));
    EXPECT_TRUE(widgets.Find("overflow"));
    EXPECT_FALSE(bindings.Contains("game.0"));
    WidgetDef replacement;
    replacement.id = "replacement";
    EXPECT_TRUE(widgets.RegisterForModule("game", replacement));
    EXPECT_TRUE(widgets.UnregisterModule("other"));
    EXPECT_FALSE(bindings.Contains("custom.effect"));
}

TEST(DeveloperWidgets, UnloadOpenPanelDropsBindingsFocusHistoryAndCallbacks) {
    DeveloperConsole console;
    int closes = 0;
    auto life = std::make_shared<int>(0);
    std::weak_ptr<int> borrowed = life;
    WidgetDef def;
    def.id = "sample.panel";
    def.default_visible = true;
    def.default_binding = KeyChord{301, 0};
    def.visibility_changed = [&](bool open) {
        EXPECT_FALSE(console.UnloadModule("sample"));
        closes += open ? 0 : 1;
    };
    def.draw = [&, life](DeveloperFrameAdapter&) {
        ++*life;
        EXPECT_FALSE(console.UnloadModule("sample"));
    };
    ASSERT_TRUE(console.Widgets().RegisterForModule("sample", std::move(def)));
    life.reset();
    console.Initialize({});
    auto& widgets = console.Widgets();
    ASSERT_TRUE(widgets.SetLayout("sample.panel", {120, 80, 640, 480, true}));
    widgets.ParameterFilter("sample.panel").front() = 'x';
    Luminumbra::Client::UI::Value current = false;
    ASSERT_TRUE(widgets.History("sample.panel").Set({"flag", "Flag", false}, current, true));
    ASSERT_FALSE(widgets.History("sample.panel").Empty());
    console.BeginRebind("sample.panel");
    ASSERT_TRUE(console.IsCapturing());
    ASSERT_NE(console.HelpText().find("sample.panel"), std::string::npos);
    DeveloperFrameAdapter frame;
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    ASSERT_FALSE(borrowed.expired());
    EXPECT_EQ(*borrowed.lock(), 1);
    EXPECT_TRUE(widgets.HasInteractivePanel());
    ASSERT_TRUE(console.UnloadModule("sample"));
    EXPECT_TRUE(borrowed.expired());
    EXPECT_EQ(closes, 1);
    EXPECT_FALSE(widgets.HasInteractivePanel());
    EXPECT_FALSE(widgets.Layout("sample.panel"));
    EXPECT_TRUE(widgets.History("sample.panel").Empty());
    EXPECT_EQ(widgets.ParameterFilter("sample.panel").front(), '\0');
    EXPECT_FALSE(console.IsCapturing());
    EXPECT_FALSE(console.Bindings().Contains("sample.panel"));
    EXPECT_FALSE(console.InvokeAction("sample.panel").success);
    EXPECT_FALSE(console.Submit("widget show sample.panel").success);
    EXPECT_EQ(console.HelpText().find("sample.panel"), std::string::npos);
    EXPECT_TRUE(widgets.Visible("perf.hud"));
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    console.Shutdown();
    EXPECT_EQ(closes, 1);
}

TEST(DeveloperCommands, BundleModesRequireExplicitPrivateConsent) {
    DeveloperConsole console;
    DeveloperHost host;
    std::vector<BundleMode> requests;
    host.queue_bundle = [&](BundleMode mode) {
        requests.push_back(mode);
        return CommandResult{};
    };
    console.Initialize(std::move(host), {});
    EXPECT_FALSE(console.Submit("capture bundle true").success);
    EXPECT_FALSE(console.Submit("capture bundle private extra").success);
    EXPECT_TRUE(requests.empty());
    ASSERT_TRUE(console.Submit("capture bundle").success);
    ASSERT_TRUE(console.Submit("capture.bundle private").success);
    ASSERT_TRUE(console.Submit("capture bundle private-renderdoc").success);
    EXPECT_EQ(requests,
              (std::vector{BundleMode::Public, BundleMode::Private, BundleMode::PrivateRenderDoc}));
}

TEST(DeveloperWidgets, DuplicateSealIndependentVisibilityAndDeferredDrawMutations) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    int calls = 0, hidden_calls = 0;
    WidgetDef first;
    first.id = "first";
    first.default_visible = true;
    first.draw = [&](DeveloperFrameAdapter&) {
        ++calls;
        widgets.SetVisible("second", true);
        widgets.Toggle("first");
        widgets.Toggle("first");
    };
    WidgetDef second;
    second.id = "second";
    second.draw = [&](DeveloperFrameAdapter&) {
        ++hidden_calls;
    };
    ASSERT_TRUE(widgets.Register(first));
    EXPECT_FALSE(widgets.Register(first));
    ASSERT_TRUE(widgets.Register(second));
    DeveloperFrameAdapter frame;
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(hidden_calls, 0);
    EXPECT_TRUE(widgets.Visible("first"));
    EXPECT_TRUE(widgets.Visible("second"));
    WidgetDef late;
    late.id = "late";
    EXPECT_FALSE(widgets.Register(late));
    widgets.SetVisible("first", false);
    widgets.SetVisible("second", false);
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(hidden_calls, 0);
    widgets.RestoreDefaults();
    EXPECT_TRUE(widgets.Visible("first"));
    EXPECT_FALSE(widgets.Visible("second"));
    EXPECT_FALSE(widgets.Toggle("unknown"));
}

TEST(DeveloperWidgets, PassiveAndUnavailableRowsNeverAcquireFocusOrDrawHidden) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    int calls = 0, availability_calls = 0;
    WidgetDef def;
    def.id = "passive";
    def.default_visible = true;
    def.presentation = Presentation::PassiveOverlay;
    def.focus_policy = FocusPolicy::Passive;
    def.available = [&] {
        ++availability_calls;
        return Availability{};
    };
    def.draw = [&](DeveloperFrameAdapter&) {
        ++calls;
    };
    ASSERT_TRUE(widgets.Register(def));
    DeveloperFrameAdapter frame;
    EXPECT_FALSE(widgets.HasInteractivePanel());
    widgets.DrawVisible(frame, Presentation::PassiveOverlay);
    EXPECT_EQ(calls, 1);
    widgets.SetVisible("passive", false);
    const int previous = availability_calls;
    widgets.DrawVisible(frame, Presentation::PassiveOverlay);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(availability_calls, previous);
}

TEST(DeveloperWidgets, EscapeClosesMostRecentlyFocusedPanelRatherThanRegistrationOrder) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    WidgetDef first;
    first.id = "first";
    WidgetDef second;
    second.id = "second";
    ASSERT_TRUE(widgets.Register(first));
    ASSERT_TRUE(widgets.Register(second));
    widgets.SetVisible("second", true);
    widgets.SetVisible("first", true);
    EXPECT_TRUE(widgets.CloseTopInteraction());
    EXPECT_FALSE(widgets.Visible("first"));
    EXPECT_TRUE(widgets.Visible("second"));
    widgets.SetVisible("first", true);
    widgets.FocusInteraction("second");
    EXPECT_TRUE(widgets.CloseTopInteraction());
    EXPECT_TRUE(widgets.Visible("first"));
    EXPECT_FALSE(widgets.Visible("second"));
}

TEST(DeveloperWidgets, BindingMutationsDuringDrawAreValidatedThenDeferred) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    WidgetDef first;
    first.id = "first";
    first.default_visible = true;
    first.default_binding = KeyChord{300, 0};
    first.draw = [&](DeveloperFrameAdapter&) {
        std::string error;
        EXPECT_TRUE(widgets.Rebind("first", KeyChord{302, 0}, error));
        EXPECT_FALSE(widgets.Rebind("second", KeyChord{302, 0}, error));
        EXPECT_EQ(bindings.Get("first"), (KeyChord{300, 0}));
        widgets.SetVisible("first", false);
        EXPECT_TRUE(widgets.Visible("first"));
    };
    WidgetDef second;
    second.id = "second";
    second.default_binding = KeyChord{301, 0};
    ASSERT_TRUE(widgets.Register(first));
    ASSERT_TRUE(widgets.Register(second));
    DeveloperFrameAdapter frame;
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(bindings.Get("first"), (KeyChord{302, 0}));
    EXPECT_FALSE(widgets.Visible("first"));
    EXPECT_EQ(bindings.Get("second"), (KeyChord{301, 0}));
    widgets.RestoreDefaults();
    EXPECT_EQ(bindings.Get("first"), (KeyChord{300, 0}));
}

TEST(DeveloperBindings, KeyChordParsingFormattingAndInvalidValues) {
    for (const auto& text : {"F1", "Ctrl+F12", "Shift+Alt+A", "[", "\\", "Space", "Ctrl+320"}) {
        const auto chord = ParseKeyChord(text);
        ASSERT_TRUE(chord.has_value()) << text;
        if (!chord.has_value())
            return;
        EXPECT_EQ(ParseKeyChord(FormatKeyChord(chord)), chord);
    }
    for (const auto& text :
         {"", "Ctrl+", "F0", "F26", "200", "340", "-1", "Ctrl+Ctrl+F1", "unknown"})
        EXPECT_FALSE(ParseKeyChord(text)) << text;
    EXPECT_EQ(FormatKeyChord(std::nullopt), "Unbound");
}

TEST_F(ConsoleFixture, RebindUnbindResetAndPersistenceFailureRetry) {
    auto& bindings = console.Bindings();
    std::string error;
    ASSERT_TRUE(console.Widgets().Rebind("perf.gpu", KeyChord{300, 2}, error));
    EXPECT_EQ(bindings.Get("perf.gpu"), (KeyChord{300, 2}));
    EXPECT_FALSE(console.Dirty());
    EXPECT_EQ(saves, 1);
    ASSERT_TRUE(console.Submit("unbind perf.gpu").success);
    EXPECT_FALSE(bindings.Get("perf.gpu"));
    save_ok = false;
    ASSERT_TRUE(console.Submit("widget hide perf.hud").success);
    EXPECT_TRUE(console.Dirty());
    EXPECT_FALSE(console.Widgets().Visible("perf.hud"));
    EXPECT_FALSE(console.Submit("settings save").success);
    save_ok = true;
    EXPECT_TRUE(console.Submit("settings save").success);
    EXPECT_FALSE(console.Dirty());
    const int before = saves;
    EXPECT_TRUE(console.Submit("settings defaults developer").success);
    EXPECT_EQ(saves, before + 1);
    EXPECT_TRUE(console.Widgets().Visible("perf.hud"));
    EXPECT_EQ(bindings.Get("perf.gpu"), (KeyChord{292, 0}));
    EXPECT_EQ(effects, 0);
}

TEST(DeveloperBindings, ScopeConflictsReservationsAndPressOnly) {
    DeveloperBindings bindings;
    ASSERT_TRUE(bindings.Register({"game", KeyChord{91, 0}, Gameplay}));
    ASSERT_TRUE(bindings.Register({"camera", KeyChord{93, 0}, FreeCamera}));
    EXPECT_FALSE(bindings.Register({"game", std::nullopt, Gameplay}));
    bindings.Reserve({256, 0}, Global | Gameplay | FreeCamera, "Escape");
    bindings.Reserve({300, 0}, Gameplay, "gameplay");
    bindings.Reserve({300, 4}, Global | Gameplay | FreeCamera, "window");
    std::string error;
    EXPECT_TRUE(bindings.Rebind("camera", KeyChord{91, 0}, error));
    EXPECT_FALSE(bindings.Rebind("game", KeyChord{256, 0}, error));
    EXPECT_FALSE(bindings.Rebind("game", KeyChord{300, 0}, error));
    EXPECT_FALSE(bindings.Rebind("camera", KeyChord{300, 4}, error));
    EXPECT_TRUE(bindings.Rebind("camera", KeyChord{300, 0}, error));
    EXPECT_FALSE(bindings.Match({91, 0}, 2, Gameplay));
    EXPECT_FALSE(bindings.Match({91, 0}, 0, Gameplay));
    EXPECT_EQ(bindings.Match({91, 0}, 1, Gameplay), "game");
    EXPECT_EQ(bindings.Match({300, 0}, 1, FreeCamera), "camera");
    bindings.external_conflict = [](KeyChord chord, unsigned) {
        return chord.key == 301 ? "current gameplay key" : "";
    };
    EXPECT_FALSE(bindings.Rebind("game", KeyChord{301, 0}, error));
}

TEST_F(ConsoleFixture, ModifierCaptureWaitsEscapeCancelsAndConflictsDoNotMutate) {
    console.BeginRebind("console.toggle");
    for (const int key : {340, 341, 342, 343, 344, 345, 346, 347}) {
        console.CaptureKey(key, 15);
        EXPECT_TRUE(console.IsCapturing());
        EXPECT_EQ(saves, 0);
    }
    console.CaptureKey(256, 0);
    EXPECT_FALSE(console.IsCapturing());
    EXPECT_EQ(saves, 0);
    console.BeginRebind("console.toggle");
    console.CaptureKey(292, 0);
    EXPECT_EQ(console.Bindings().Get("console.toggle"), (KeyChord{290, 0}));
    console.BeginRebind("console.toggle");
    console.CaptureKey(301, 2);
    EXPECT_EQ(console.Bindings().Get("console.toggle"), (KeyChord{301, 2}));
}

void ExpectGameplayModifierCapture(int actionIndex, int key) {
    UiInputRouter router;
    UiInputOwnership ownership;
    ownership.binding_capture = true;
    router.SetOwnership(ownership);
    ASSERT_EQ(router.Key(key, 1, false, false), KeyRoute::Capture);
    int pendingAction = actionIndex;
    const auto captured = CaptureGameplayBinding(pendingAction, key, 1);
    ASSERT_TRUE(captured.has_value());
    if (!captured.has_value())
        return;
    EXPECT_EQ(captured->actionIndex, actionIndex);
    EXPECT_EQ(captured->key, key);
    EXPECT_EQ(pendingAction, -1);
}

TEST(GameplayBindingCapture, StandaloneLeftAndRightModifiersCompleteCapture) {
    // Crouch/Sprint occupy indices 5/6 and default to GLFW Control/Shift (341/340).
    for (const int actionIndex : {5, 6})
        for (const int key : {340, 341, 342, 343, 344, 345, 346, 347})
            ExpectGameplayModifierCapture(actionIndex, key);
}

TEST(GameplayBindingCapture, ReleasesRepeatsAndEscapePreserveBindingSemantics) {
    int pendingAction = 5;
    EXPECT_FALSE(CaptureGameplayBinding(pendingAction, 341, 0));
    EXPECT_EQ(pendingAction, 5);
    EXPECT_FALSE(CaptureGameplayBinding(pendingAction, 341, 2));
    EXPECT_EQ(pendingAction, 5);
    EXPECT_FALSE(CaptureGameplayBinding(pendingAction, 256, 1));
    EXPECT_EQ(pendingAction, -1);
    EXPECT_FALSE(CaptureGameplayBinding(pendingAction, 340, 1));
    EXPECT_EQ(pendingAction, -1);
}

TEST_F(ConsoleFixture, LodCrossfadeRequiresExplicitBoolean) {
    EXPECT_FALSE(console.Submit("render lod-crossfade-all yes").success);
    EXPECT_EQ(effects, 0);
    for (const bool enabled : {true, false}) {
        const std::string value = enabled ? "true" : "false";
        ASSERT_TRUE(console.Submit("render lod-crossfade-all " + value).success);
        EXPECT_EQ(last_effect, "render lod-crossfade-all");
        ASSERT_EQ(last_arguments.size(), 1u);
        EXPECT_EQ(std::get<bool>(last_arguments.front()), enabled);
    }
}

TEST_F(ConsoleFixture, InvalidTypedCommandsHaveNoEffects) {
    for (const std::string line : {"unknown",
                                   "time scale",
                                   "time scale nan",
                                   "time scale inf",
                                   "time scale -1",
                                   "time scale 17",
                                   "time scale 2x",
                                   "time scale 1 extra",
                                   "render debug bogus",
                                   "render wireframe 1",
                                   "shader watch yes",
                                   "shader reload missing",
                                   "shader reload terrain extra",
                                   "widget show missing",
                                   "widget show perf.hud extra",
                                   "bind missing F2",
                                   "bind perf.hud nonsense",
                                   "bind perf.hud Ctrl+",
                                   "unbind missing",
                                   "log level missing",
                                   "help missing",
                                   "time scale 1\n",
                                   "help \"unterminated"}) {
        EXPECT_FALSE(console.Submit(line).success) << line;
    }
    EXPECT_FALSE(console.Submit(std::string(4097, 'x')).success);
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(saves, 0);
    EXPECT_TRUE(console.Widgets().Visible("perf.hud"));
}

TEST_F(ConsoleFixture, FreeFlightNeedsAnExplicitHostGrant) {
    const auto refused = console.Submit("player noclip");
    EXPECT_FALSE(refused.success);
    EXPECT_NE(refused.message.find("QA client"), std::string::npos);
    EXPECT_EQ(effects, 0);

    DeveloperConsole qa;
    DeveloperHost host;
    host.allow_noclip = true;
    host.execute = [&](const std::string& name, const CommandArguments&) {
        ++effects;
        last_effect = name;
        return CommandResult{};
    };
    qa.Initialize(std::move(host));
    EXPECT_TRUE(qa.Submit("player noclip").success);
    EXPECT_EQ(effects, 1);
    EXPECT_EQ(last_effect, "player noclip");
}

TEST_F(ConsoleFixture, TextButtonsAndBindingsDispatchTheSameOperation) {
    EXPECT_TRUE(console.Submit("shader reload all").success);
    EXPECT_EQ(last_effect, "shader reload");
    EXPECT_TRUE(console.Commands().Dispatch("shader reload", {"all"}).success);
    EXPECT_TRUE(console.InvokeAction("shader.reload").success);
    EXPECT_EQ(effects, 3);
    EXPECT_EQ(last_effect, "shader reload");
    EXPECT_TRUE(console.Submit("shader reload \"terrain\"").success);
    ASSERT_EQ(last_arguments.size(), 1u);
    EXPECT_EQ(std::get<std::string>(last_arguments[0]), "terrain");
    EXPECT_TRUE(console.Submit("time scale 0").success);
    EXPECT_EQ(std::get<float>(last_arguments[0]), 0.0f);
    EXPECT_TRUE(console.Submit("time scale 16").success);
    EXPECT_EQ(std::get<float>(last_arguments[0]), 16.0f);
    console.Commands().Dispatch("widget show", {"perf.gpu"});
    EXPECT_TRUE(console.Widgets().Visible("perf.gpu"));
    console.InvokeAction("perf.gpu");
    EXPECT_FALSE(console.Widgets().Visible("perf.gpu"));
    const auto match = console.Bindings().Match({292, 0}, 1, Gameplay);
    ASSERT_TRUE(match.has_value());
    if (!match.has_value())
        return;
    console.InvokeAction(*match);
    EXPECT_TRUE(console.Widgets().Visible("perf.gpu"));
    EXPECT_TRUE(console.Submit("help \"time scale\"").message.find("time scale") !=
                std::string::npos);
    EXPECT_TRUE(console.Submit("bind console.toggle Ctrl+F12").success);
    EXPECT_TRUE(console.Submit("bindings").message.find("Ctrl+F12") != std::string::npos);
}

TEST_F(ConsoleFixture, HelpListsScopesForDefaultReboundAndUnboundTimeShortcuts) {
    const auto expect_help = [&](const std::string& slower,
                                 const std::string& faster,
                                 const std::string& reset) {
        for (const auto& help : {console.HelpText(),
                                 console.Submit("help").message,
                                 console.Submit("bindings").message}) {
            EXPECT_NE(help.find("time.slower = " + slower + " (scopes: gameplay)\n"),
                      std::string::npos);
            EXPECT_NE(help.find("time.faster = " + faster + " (scopes: gameplay)\n"),
                      std::string::npos);
            EXPECT_NE(help.find("time.reset = " + reset + " (scopes: gameplay, free camera)\n"),
                      std::string::npos);
            EXPECT_NE(help.find("console.toggle = F1 (scopes: global, gameplay, free camera)\n"),
                      std::string::npos);
            EXPECT_NE(help.find("perf.hud = Unbound (scopes: global, gameplay, free camera)\n"),
                      std::string::npos);
        }
    };
    expect_help("[", "]", "\\");
    ASSERT_TRUE(console.Submit("bind time.slower Ctrl+A").success);
    ASSERT_TRUE(console.Submit("bind time.faster Ctrl+B").success);
    ASSERT_TRUE(console.Submit("bind time.reset Ctrl+C").success);
    expect_help("Ctrl+A", "Ctrl+B", "Ctrl+C");
    ASSERT_TRUE(console.Submit("unbind time.slower").success);
    ASSERT_TRUE(console.Submit("unbind time.faster").success);
    ASSERT_TRUE(console.Submit("unbind time.reset").success);
    expect_help("Unbound", "Unbound", "Unbound");
}

TEST(DeveloperCommands, UnavailableExecutionAndDuplicateDefinitions) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    DeveloperCommandRegistry commands(widgets, bindings);
    int effects = 0;
    CommandDef def{"effect",
                   "Unavailable effect",
                   {},
                   [] { return Availability{false, "No renderer"}; },
                   [&](const CommandArguments&) {
                       ++effects;
                       return CommandResult{};
                   }};
    EXPECT_TRUE(commands.Register(def));
    EXPECT_FALSE(commands.Register(def));
    EXPECT_FALSE(commands.Submit("effect").success);
    EXPECT_EQ(effects, 0);
    EXPECT_TRUE(commands.Help().find("No renderer") != std::string::npos);
    commands.Seal();
    def.name = "late";
    EXPECT_FALSE(commands.Register(def));
}

namespace Engine = Luminumbra::Commands;

struct EngineCommandsFixture : testing::Test {
    Engine::Registry registry;
    int effects = 0;
    int availability_queries = 0;
    bool enabled = true;
    std::string reason = "Service offline";
    Engine::Result next_result{Engine::Status::Ok, "applied"};
    std::vector<Engine::Value> received;
    Engine::Context received_context;

    Engine::Definition Definition(const std::string& name = "test.adjust") {
        return {name,
                "Adjust local diagnostics",
                {{"enabled", Engine::ArgumentType::Bool},
                 {"gain", Engine::ArgumentType::Float, false, {}, 0, 16},
                 {"mode", Engine::ArgumentType::Enum, false, {"off", "on"}},
                 {"label", Engine::ArgumentType::String, true}},
                Engine::Authority::Local,
                this,
                [](void* state) {
                    auto& fixture = *static_cast<EngineCommandsFixture*>(state);
                    ++fixture.availability_queries;
                    return Engine::Availability{fixture.enabled, fixture.reason};
                },
                [](void* state, const Engine::Invocation& invocation) {
                    auto& fixture = *static_cast<EngineCommandsFixture*>(state);
                    ++fixture.effects;
                    fixture.received.assign(invocation.arguments.begin(),
                                            invocation.arguments.end());
                    fixture.received_context = invocation.context;
                    return fixture.next_result;
                }};
    }
};

TEST_F(EngineCommandsFixture, TextAndStructuredEntryPointsHaveEqualTypedResults) {
    ASSERT_TRUE(registry.Register(Definition()));
    registry.Seal();
    const auto text = registry.Submit("test.adjust true 0 on \"a \\\"label\\\" \\\\\"",
                                      {Engine::EntryPoint::Console, Engine::Authority::Local});
    ASSERT_EQ(text.status, Engine::Status::Ok);
    const auto typed = received;
    const auto direct = registry.Dispatch("test.adjust",
                                          {"true", "0", "on", "a \"label\" \\"},
                                          {Engine::EntryPoint::Panel, Engine::Authority::Local});
    EXPECT_EQ(text, direct);
    EXPECT_EQ(received, typed);
    EXPECT_EQ(received_context.entry, Engine::EntryPoint::Panel);
    EXPECT_EQ(std::get<float>(received[1]), 0.0f);
    ASSERT_EQ(registry.History().size(), 2u);
    EXPECT_EQ(registry.History()[0].context.entry, Engine::EntryPoint::Console);
    EXPECT_EQ(registry.History()[1].context.entry, Engine::EntryPoint::Panel);
    EXPECT_EQ(registry.History()[0].result, registry.History()[1].result);
    EXPECT_EQ(registry.History()[0].arguments, registry.History()[1].arguments);
    EXPECT_EQ(registry.Submit("test.adjust false 16 off").status, Engine::Status::Ok);
    EXPECT_EQ(std::get<float>(received[1]), 16.0f);
    EXPECT_EQ(received.size(), 3u);
    EXPECT_EQ(received_context.entry, Engine::EntryPoint::Headless);
    EXPECT_EQ(registry.Submit("test.adjust false 1 off \"\"").status, Engine::Status::Ok);
    ASSERT_EQ(received.size(), 4u);
    EXPECT_TRUE(std::get<std::string>(received[3]).empty());
}

TEST_F(EngineCommandsFixture, InvalidInputNeverQueriesAvailabilityOrExecutes) {
    ASSERT_TRUE(registry.Register(Definition()));
    registry.Seal();
    for (const std::string line : {"test.adjust",
                                   "test.adjust yes 1 on",
                                   "test.adjust true -1 on",
                                   "test.adjust true 17 on",
                                   "test.adjust true nan on",
                                   "test.adjust true inf on",
                                   "test.adjust true 1e38 on",
                                   "test.adjust true 1e999 on",
                                   "test.adjust true 1x on",
                                   "test.adjust true \"\" on",
                                   "test.adjust true 1 unknown",
                                   "test.adjust true 1 on x extra",
                                   "test.adjust true 1 on \"unterminated",
                                   "test.adjust true 1 on \"escape\\q\"",
                                   "test.adjust true 1 on \"escape\\",
                                   "test.adjust true 1 on\n",
                                   "test.adjust true 1 on\r"}) {
        EXPECT_EQ(registry.Submit(line).status, Engine::Status::InvalidInput) << line;
    }
    EXPECT_EQ(registry.Submit(std::string("test.adjust true 1 on\0tail", 26)).status,
              Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Submit(std::string(Engine::Registry::MaxInput + 1, 'x')).status,
              Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Dispatch("test.adjust", {"true", "1", "on\n"}).status,
              Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Dispatch("test.adjust", {"true", "1", "on", std::string(4096, 'x')}).status,
              Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Dispatch("test.adjust", std::vector<std::string>(17, "x")).status,
              Engine::Status::InvalidInput);
    std::string many = "test.adjust";
    for (std::size_t i = 0; i < Engine::Registry::MaxArguments + 1; ++i) {
        many += " x";
    }
    EXPECT_EQ(registry.Submit(many).status, Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Submit(many + " ").status, Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Dispatch(std::string(129, 'x')).status, Engine::Status::InvalidInput);
    EXPECT_EQ(registry.Dispatch("test.unknown").status, Engine::Status::UnknownCommand);
    EXPECT_EQ(registry.Submit(" \t ").status, Engine::Status::Ok);
    EXPECT_EQ(availability_queries, 0);
    EXPECT_EQ(effects, 0);
}

TEST_F(EngineCommandsFixture, UnavailableAndDeniedCommandsExplainWithoutEffects) {
    ASSERT_TRUE(registry.Register(Definition()));
    auto authoritative = Definition("world.change");
    authoritative.authority = Engine::Authority::Authoritative;
    ASSERT_TRUE(registry.Register(authoritative));
    EXPECT_EQ(registry.Submit("test.adjust true 1 on").status, Engine::Status::Denied);
    registry.Seal();
    enabled = false;
    const auto unavailable = registry.Submit("test.adjust true 1 on");
    EXPECT_EQ(unavailable.status, Engine::Status::Unavailable);
    EXPECT_EQ(unavailable.message, reason);
    EXPECT_NE(registry.Help("test.adjust").find(reason), std::string::npos);
    reason.clear();
    EXPECT_EQ(registry.Submit("test.adjust true 1 on").message, "Command unavailable");
    EXPECT_NE(registry.Help("test.adjust").find("Command unavailable"), std::string::npos);
    enabled = true;
    for (const auto authority : {Engine::Authority::Local, Engine::Authority::Authoritative}) {
        const auto denied =
            registry.Submit("world.change true 1 on", {Engine::EntryPoint::Headless, authority});
        EXPECT_EQ(denied.status, Engine::Status::Denied);
        EXPECT_FALSE(denied.message.empty());
    }
    EXPECT_NE(registry.Help("world.change").find("Authoritative execution"), std::string::npos);
    EXPECT_EQ(registry
                  .Submit("test.adjust true 1 on",
                          {Engine::EntryPoint::Console, Engine::Authority::Authoritative})
                  .status,
              Engine::Status::Denied);
    EXPECT_EQ(registry
                  .Submit("test.adjust true 1 on",
                          {static_cast<Engine::EntryPoint>(99), Engine::Authority::Local})
                  .status,
              Engine::Status::Denied);
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(registry.History().back().result.status, Engine::Status::Denied);
}

TEST_F(EngineCommandsFixture, HelpAndCompletionExposeTypesRangesAndStableNames) {
    ASSERT_TRUE(registry.Register(Definition("test.zebra")));
    ASSERT_TRUE(registry.Register(Definition("test.adjust")));
    registry.Seal();
    const auto help = registry.Help("test.adjust");
    EXPECT_NE(help.find("<enabled:true|false>"), std::string::npos);
    EXPECT_NE(help.find("<gain:float 0..16>"), std::string::npos);
    EXPECT_NE(help.find("<mode:off|on|>"), std::string::npos);
    EXPECT_NE(help.find("[label:string]"), std::string::npos);
    EXPECT_EQ(registry.Complete("test."), (std::vector<std::string>{"test.adjust", "test.zebra"}));
    EXPECT_EQ(registry.Complete("test.a"), (std::vector<std::string>{"test.adjust"}));
    EXPECT_EQ(registry.Complete(""), registry.Complete("test."));
    EXPECT_TRUE(registry.Complete("missing").empty());
    EXPECT_TRUE(registry.Complete(std::string(129, 'x')).empty());
    EXPECT_TRUE(registry.Help("missing").empty());
    EXPECT_EQ(effects, 0);
}

// The one-argument form is a published signature. Hosts that print it keep the same text.
TEST_F(EngineCommandsFixture, PublishedHelpTextStaysStable) {
    ASSERT_TRUE(registry.Register(Definition()));
    auto authoritative = Definition("world.change");
    authoritative.authority = Engine::Authority::Authoritative;
    ASSERT_TRUE(registry.Register(authoritative));
    registry.Seal();
    const std::string usage = " <enabled:true|false> <gain:float 0..16> <mode:off|on|> "
                              "[label:string] — Adjust local diagnostics";
    EXPECT_EQ(registry.Help("test.adjust"), "test.adjust" + usage);
    EXPECT_EQ(registry.Help("test.adjust", false), "test.adjust" + usage + " (local, modify)");
    EXPECT_EQ(registry.Help("world.change"),
              "world.change" + usage + " (unavailable: Authoritative execution is unavailable)");
    enabled = false;
    EXPECT_EQ(registry.Help("test.adjust"),
              "test.adjust" + usage + " (unavailable: Service offline)");
}

TEST_F(EngineCommandsFixture, DefinitionValidationIsAtomicAndSealingIsFinal) {
    auto definition = Definition();
    EXPECT_TRUE(registry.Register(definition));
    EXPECT_FALSE(registry.Register(definition));
    for (const std::string name : {"", "bare", ".prefix", "suffix.", "two..dots", "has space.x"}) {
        definition.name = name;
        EXPECT_FALSE(registry.Register(definition));
    }
    definition.name = std::string(129, 'x');
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[0].optional = true;
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[1].minimum = 17;
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[1].minimum = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[1].minimum = 0;
    definition.arguments[1].maximum = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[2].choices.clear();
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[2].choices = {""};
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[2].choices = {"new\nline"};
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[2].choices.assign(65, "choice");
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[0].choices = {"unexpected"};
    EXPECT_FALSE(registry.Register(definition));
    definition.arguments[0].choices.clear();
    definition.arguments[0].name.clear();
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[0].type = static_cast<Engine::ArgumentType>(99);
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments.resize(17);
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.description.assign(Engine::Registry::MaxInput + 1, 'x');
    EXPECT_FALSE(registry.Register(definition));
    definition.description.assign(Engine::Registry::MaxInput, 'x');
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.arguments[2].choices = {std::string(4096, 'x')};
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.execute = nullptr;
    EXPECT_FALSE(registry.Register(definition));
    definition = Definition("test.invalid");
    definition.authority = static_cast<Engine::Authority>(99);
    EXPECT_FALSE(registry.Register(definition));
    EXPECT_EQ(registry.Complete(""), (std::vector<std::string>{"test.adjust"}));
    EXPECT_TRUE(registry.Register(Definition("test.invalid")));
    registry.Seal();
    EXPECT_FALSE(registry.Register(Definition("test.late")));
    EXPECT_EQ(effects, 0);
}

TEST_F(EngineCommandsFixture, CommandCountAndHistoryPayloadsStayBounded) {
    for (std::size_t i = 0; i < Engine::Registry::MaxCommands; ++i) {
        ASSERT_TRUE(registry.Register(Definition("test.command" + std::to_string(i))));
    }
    EXPECT_FALSE(registry.Register(Definition("test.overflow")));
    EXPECT_EQ(registry.Complete("").size(), Engine::Registry::MaxCommands);
    registry.Seal();
    next_result.message.assign(Engine::Registry::MaxInput + 1, 'x');
    const std::size_t label_size = Engine::Registry::MaxInput -
                                   std::string("test.command0").size() -
                                   std::string("true1on").size() - 4;
    const std::string label(label_size, 'x');
    for (std::size_t i = 0; i < Engine::Registry::MaxHistory + 5; ++i) {
        const std::string name = "test.command" + std::to_string(i);
        const std::string entry_label(
            label_size - (name.size() - std::string("test.command0").size()), 'x');
        const auto result = registry.Dispatch(name, {"true", "1", "on", entry_label});
        ASSERT_EQ(result.status, Engine::Status::Ok);
        EXPECT_EQ(result.message.size(), Engine::Registry::MaxInput);
        EXPECT_LE(registry.History().size(), Engine::Registry::MaxHistory);
    }
    ASSERT_EQ(registry.History().size(), Engine::Registry::MaxHistory);
    EXPECT_EQ(registry.History().front().name, "test.command5");
    EXPECT_EQ(registry.History().back().name, "test.command132");
    for (const auto& entry : registry.History()) {
        std::size_t input_bytes = entry.name.size();
        for (const auto& argument : entry.arguments) {
            input_bytes += 1 + argument.size();
        }
        EXPECT_EQ(input_bytes, Engine::Registry::MaxInput);
        EXPECT_EQ(entry.result.message.size(), Engine::Registry::MaxInput);
    }
    next_result = {Engine::Status::Failed, "Host refused"};
    EXPECT_EQ(registry.Submit("test.command1 true 1 on"), next_result);
    ASSERT_EQ(registry.History().size(), Engine::Registry::MaxHistory);
    EXPECT_EQ(registry.History().back().name, "test.command1");
    EXPECT_EQ(registry.History().back().result, next_result);
    EXPECT_EQ(registry.Dispatch("test.command0", {"true", "1", "on", label + "x"}).status,
              Engine::Status::InvalidInput);
    EXPECT_EQ(registry.History().back().name, "test.command1");
}

TEST_F(EngineCommandsFixture, ReplayingOldestEntryCopiesArgumentsBeforeEviction) {
    ASSERT_TRUE(registry.Register(Definition()));
    registry.Seal();
    const std::string label(1024, 'x');
    ASSERT_EQ(registry.Dispatch("test.adjust", {"true", "4", "on", label}).status,
              Engine::Status::Ok);
    for (std::size_t i = 1; i < Engine::Registry::MaxHistory; ++i)
        ASSERT_EQ(registry.Submit("test.adjust false 2 off").status, Engine::Status::Ok);
    const auto& first = registry.History().front();
    ASSERT_EQ(registry.Dispatch(first.name, first.arguments, first.context).status,
              Engine::Status::Ok);
    EXPECT_EQ(registry.History().back().arguments,
              (std::vector<std::string>{"true", "4", "on", label}));
}

TEST_F(EngineCommandsFixture, AmbiguousSchemasAndInvalidPermissionsLeaveNoRegistration) {
    auto def = Definition();
    def.arguments[2].choices.push_back("off");
    EXPECT_FALSE(registry.Register(def));
    def = Definition();
    def.arguments[1].name = "enabled";
    EXPECT_FALSE(registry.Register(def));
    def = Definition();
    def.permission = static_cast<Engine::Permission>(99);
    EXPECT_FALSE(registry.Register(def));
    def.permission = Engine::Permission::ReadOnly;
    def.authority = Engine::Authority::Authoritative;
    EXPECT_FALSE(registry.Register(def));
    EXPECT_TRUE(registry.Complete("").empty());
    ASSERT_TRUE(registry.Register(Definition()));
    registry.Seal();
    EXPECT_FALSE(registry.SealForTicks());
    EXPECT_EQ(registry
                  .Submit("test.adjust true 1 on",
                          {Engine::EntryPoint::Panel,
                           Engine::Authority::Local,
                           static_cast<Engine::Permission>(99)})
                  .status,
              Engine::Status::Denied);
    EXPECT_EQ(availability_queries, 0);
    EXPECT_EQ(effects, 0);
}

TEST_F(EngineCommandsFixture, TickQueueRefusesOverflowAndRechecksAvailabilityAtTheBoundary) {
    auto def = Definition("world.adjust");
    def.authority = Engine::Authority::Authoritative;
    ASSERT_TRUE(registry.Register(def));
    constexpr auto last = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(registry.SealForTicks(last));
    ASSERT_TRUE(registry.SealForTicks(last - 1));
    const Engine::Context host{Engine::EntryPoint::Headless, Engine::Authority::Authoritative};
    for (std::size_t i = 0; i < Engine::Registry::MaxPending; ++i)
        ASSERT_EQ(registry.Submit("world.adjust true 1 on", host).status, Engine::Status::Queued);
    EXPECT_EQ(registry.Submit("world.adjust true 2 on", host).status, Engine::Status::Unavailable);
    EXPECT_FALSE(registry.ApplyTick(0).accepted);
    EXPECT_EQ(registry.PendingCount(), Engine::Registry::MaxPending);
    EXPECT_EQ(effects, 0);
    enabled = false;
    const auto batch = registry.ApplyTick(last);
    ASSERT_TRUE(batch.accepted);
    ASSERT_EQ(batch.entries.size(), Engine::Registry::MaxPending);
    for (const auto& entry : batch.entries) {
        EXPECT_EQ(entry.result.status, Engine::Status::Unavailable);
        EXPECT_EQ(entry.result.message, reason);
        EXPECT_EQ(entry.result.tick, last);
    }
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(registry.PendingCount(), 0u);
    enabled = true;
    EXPECT_EQ(registry.Submit("world.adjust true 1 on", host).status, Engine::Status::Denied);
    EXPECT_FALSE(registry.ApplyTick(0).accepted);
}

TEST_F(EngineCommandsFixture, ModulesRegisterOnceAsAWholeBeforeAndAfterSealing) {
    ASSERT_TRUE(registry.Register(Definition("host.adjust")));
    const std::vector<Engine::Definition> batch{Definition("mod.a"), Definition("mod.b")};
    ASSERT_TRUE(registry.RegisterForModule("mod", batch));
    registry.Seal();
    // Every refusal leaves the inventory unchanged.
    const auto inventory = registry.Complete("");
    const auto refused = [&](std::string_view owner, std::vector<Engine::Definition> definitions) {
        EXPECT_FALSE(registry.RegisterForModule(owner, definitions)) << owner;
        EXPECT_EQ(registry.Complete(""), inventory) << owner;
    };
    refused("mod", {Definition("mod.c")});
    refused("late", {});
    refused("", {Definition("late.a")});
    refused("late mod", {Definition("late.a")});
    refused(std::string(Engine::Registry::MaxModuleName + 1, 'a'), {Definition("late.a")});
    refused("late", {Definition("late.a"), Definition("host.adjust")});
    refused("late", {Definition("late.a"), Definition("late.a")});
    auto invalid = Definition("late.b");
    invalid.execute = nullptr;
    refused("late", {Definition("late.a"), invalid});
    std::vector<Engine::Definition> many;
    for (std::size_t i = 0; i + inventory.size() <= Engine::Registry::MaxCommands; ++i)
        many.push_back(Definition("late.n" + std::to_string(i)));
    refused("late", many);
    const std::vector<Engine::Definition> late{Definition("late.a")};
    ASSERT_TRUE(registry.RegisterForModule("late", late));
    EXPECT_EQ(registry.Submit("late.a true 1 on").status, Engine::Status::Ok);
    EXPECT_FALSE(registry.UnregisterModule(""));
    EXPECT_TRUE(registry.UnregisterModule("missing"));
    ASSERT_TRUE(registry.UnregisterModule("mod"));
    EXPECT_EQ(registry.Complete(""), (std::vector<std::string>{"host.adjust", "late.a"}));
    EXPECT_EQ(registry.Submit("mod.a true 1 on").status, Engine::Status::UnknownCommand);
    EXPECT_TRUE(registry.Help("mod.a").empty());
    EXPECT_EQ(registry.Submit("host.adjust true 1 on").status, Engine::Status::Ok);
    EXPECT_EQ(registry.Submit("late.a true 1 on").status, Engine::Status::Ok);
    EXPECT_TRUE(registry.RegisterForModule("mod", batch));
    EXPECT_EQ(effects, 3);
}

TEST_F(EngineCommandsFixture, UnloadCancelsOnlyItsOwnQueuedCommands) {
    const auto authoritative = [&](const std::string& name) {
        auto definition = Definition(name);
        definition.authority = Engine::Authority::Authoritative;
        return definition;
    };
    // The removed owner sits first, so every later definition changes position.
    ASSERT_TRUE(registry.RegisterForModule("mod", std::vector{authoritative("mod.adjust")}));
    ASSERT_TRUE(registry.RegisterForModule("kept", std::vector{authoritative("kept.adjust")}));
    ASSERT_TRUE(registry.SealForTicks());
    const Engine::Context host{Engine::EntryPoint::Headless, Engine::Authority::Authoritative};
    ASSERT_EQ(registry.Submit("mod.adjust true 1 on", host).status, Engine::Status::Queued);
    ASSERT_EQ(registry.Submit("kept.adjust true 2 on", host).status, Engine::Status::Queued);
    ASSERT_EQ(registry.Submit("mod.adjust true 3 on", host).status, Engine::Status::Queued);
    const auto queries = availability_queries;
    ASSERT_TRUE(registry.UnregisterModule("mod"));
    ASSERT_TRUE(registry.UnregisterModule("mod"));
    ASSERT_TRUE(registry.RegisterForModule("mod", std::vector{authoritative("mod.adjust")}));
    const auto batch = registry.ApplyTick(1);
    ASSERT_TRUE(batch.accepted);
    ASSERT_EQ(batch.entries.size(), 3u);
    for (const std::size_t index : {0u, 2u}) {
        EXPECT_EQ(batch.entries[index].name, "mod.adjust");
        EXPECT_EQ(batch.entries[index].result.status, Engine::Status::Unavailable);
        EXPECT_EQ(batch.entries[index].result.message, "Command module unloaded");
        EXPECT_EQ(batch.entries[index].result.tick, 1u);
    }
    EXPECT_EQ(batch.entries[1].name, "kept.adjust");
    EXPECT_EQ(batch.entries[1].result.status, Engine::Status::Ok);
    EXPECT_EQ(effects, 1);
    EXPECT_EQ(availability_queries, queries + 1);
    EXPECT_EQ(std::get<float>(received[1]), 2.0f);
}

TEST(EngineCommandModules, CallbacksCannotChangeModulesOrExtendTheExecutingQueue) {
    struct Reentrant {
        Engine::Registry registry;
        int attempts = 0;
        void Attempt() {
            ++attempts;
            EXPECT_TRUE(registry.InCallback());
            EXPECT_FALSE(registry.UnregisterModule("mod"));
            EXPECT_FALSE(registry.RegisterForModule("late", std::vector{Command("late.run")}));
            EXPECT_FALSE(registry.ApplyTick(registry.CompletedTick() + 1).accepted);
            EXPECT_FALSE(registry.RestartTicks(0).accepted);
        }
        Engine::Definition Command(const std::string& name) {
            Engine::Definition definition;
            definition.name = name;
            definition.authority = Engine::Authority::Authoritative;
            definition.state = this;
            definition.available = [](void* state) {
                static_cast<Reentrant*>(state)->Attempt();
                return Engine::Availability{};
            };
            definition.execute = [](void* state, const Engine::Invocation& invocation) {
                auto& self = *static_cast<Reentrant*>(state);
                self.Attempt();
                EXPECT_EQ(self.registry.Submit("mod.run", invocation.context).status,
                          Engine::Status::Unavailable);
                return Engine::Result{};
            };
            return definition;
        }
    } state;
    ASSERT_TRUE(state.registry.RegisterForModule("mod", std::vector{state.Command("mod.run")}));
    ASSERT_TRUE(state.registry.SealForTicks());
    const Engine::Context host{Engine::EntryPoint::Headless, Engine::Authority::Authoritative};
    ASSERT_EQ(state.registry.Submit("mod.run", host).status, Engine::Status::Queued);
    const auto batch = state.registry.ApplyTick(1);
    ASSERT_EQ(batch.entries.size(), 1u);
    EXPECT_EQ(batch.entries[0].result.status, Engine::Status::Ok);
    EXPECT_GE(state.attempts, 3);
    EXPECT_EQ(state.registry.PendingCount(), 0u);
    EXPECT_FALSE(state.registry.InCallback());
    EXPECT_TRUE(state.registry.UnregisterModule("mod"));
}

TEST_F(EngineCommandsFixture, RestartingTicksReturnsQueuedWorkAndRebasesTheNextTick) {
    auto definition = Definition("world.adjust");
    definition.authority = Engine::Authority::Authoritative;
    ASSERT_TRUE(registry.Register(definition));
    EXPECT_FALSE(registry.RestartTicks(4).accepted);
    ASSERT_TRUE(registry.SealForTicks(9));
    const Engine::Context host{Engine::EntryPoint::Headless, Engine::Authority::Authoritative};
    ASSERT_EQ(registry.Submit("world.adjust true 1 on", host).tick, 10u);
    EXPECT_FALSE(registry.RestartTicks(std::numeric_limits<std::uint64_t>::max()).accepted);
    EXPECT_EQ(registry.PendingCount(), 1u);
    const auto cancelled = registry.RestartTicks(4);
    ASSERT_TRUE(cancelled.accepted);
    ASSERT_EQ(cancelled.entries.size(), 1u);
    EXPECT_EQ(cancelled.entries[0].name, "world.adjust");
    EXPECT_EQ(cancelled.entries[0].result.status, Engine::Status::Unavailable);
    EXPECT_FALSE(registry.ApplyTick(10).accepted);
    const auto next = registry.ApplyTick(5);
    EXPECT_TRUE(next.accepted);
    EXPECT_TRUE(next.entries.empty());
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(registry.CompletedTick(), 5u);
}

TEST_F(EngineCommandsFixture, ConsoleRoutesOnlyUnknownNamesToTheSession) {
    auto definition = Definition("game.adjust");
    definition.authority = Engine::Authority::Authoritative;
    // A local name always wins, so a module cannot intercept a developer command.
    auto shadow = Definition("console.widgets");
    shadow.authority = Engine::Authority::Authoritative;
    ASSERT_TRUE(registry.RegisterForModule("game", std::vector{definition, shadow}));
    ASSERT_TRUE(registry.SealForTicks());
    auto permission = Engine::Permission::Modify;
    DeveloperHost host;
    host.session_commands = [&]() -> const Engine::Registry* {
        return &registry;
    };
    host.submit_session = [&](const std::string& line) {
        return registry.Submit(
            line, {Engine::EntryPoint::Console, Engine::Authority::Authoritative, permission});
    };
    DeveloperConsole console;
    console.Initialize(std::move(host));

    const auto queued = console.Submit("game.adjust true 1 on");
    EXPECT_TRUE(queued.success);
    EXPECT_NE(queued.message.find("tick 1"), std::string::npos);
    EXPECT_EQ(registry.PendingCount(), 1u);
    EXPECT_FALSE(console.Submit("game.adjust true 99 on").success);
    EXPECT_FALSE(console.Submit("game.missing").success);
    permission = Engine::Permission::ReadOnly;
    EXPECT_FALSE(console.Submit("game.adjust true 1 on").success);
    permission = Engine::Permission::Modify;
    EXPECT_TRUE(console.Submit("console.widgets").success);
    EXPECT_TRUE(console.Submit("widgets").success);
    EXPECT_EQ(registry.PendingCount(), 1u);
    EXPECT_EQ(effects, 0);

    EXPECT_NE(console.HelpText().find("game.adjust"), std::string::npos);
    EXPECT_EQ(console.Complete("game."), (std::vector<std::string>{"game.adjust"}));
    EXPECT_EQ(console.Complete("game.adjust t"), (std::vector<std::string>{"game.adjust true"}));

    // Unload while the console holds a queued command.
    ASSERT_TRUE(registry.UnregisterModule("game"));
    EXPECT_EQ(console.HelpText().find("game.adjust"), std::string::npos);
    EXPECT_TRUE(console.Complete("game.").empty());
    EXPECT_FALSE(console.Submit("game.adjust true 1 on").success);
    const auto batch = registry.ApplyTick(1);
    ASSERT_EQ(batch.entries.size(), 1u);
    console.ReportSessionResults(batch.entries);
    EXPECT_EQ(effects, 0);
}

struct CommandBattery {
    float charge = 1;
    std::uint64_t last_tick = 0;
    bool visible = false;

    std::uint32_t AuthorityHash() const {
        Luminumbra::Core::Crc32Accumulator hash;
        hash.Update(&charge, sizeof(charge));
        hash.Update(&last_tick, sizeof(last_tick));
        return hash.Value();
    }

    bool Register(Engine::Registry& commands) {
        Engine::Definition change;
        change.name = "battery.adjust";
        change.arguments = {{"delta", Engine::ArgumentType::Float, false, {}, -10, 10}};
        change.authority = Engine::Authority::Authoritative;
        change.state = this;
        change.execute = [](void* state, const Engine::Invocation& invocation) {
            auto& battery = *static_cast<CommandBattery*>(state);
            constexpr luminumbra::core::Resource resource(&CommandBattery::charge, 0.0f, 10.0f);
            resource.adjust(battery, std::get<float>(invocation.arguments.front()));
            battery.last_tick = invocation.tick;
            return Engine::Result{Engine::Status::Ok, std::to_string(battery.charge)};
        };
        Engine::Definition view;
        view.name = "battery.show";
        view.state = this;
        view.execute = [](void* state, const Engine::Invocation&) {
            static_cast<CommandBattery*>(state)->visible = true;
            return Engine::Result{};
        };
        Engine::Definition read;
        read.name = "battery.read";
        read.permission = Engine::Permission::ReadOnly;
        read.state = this;
        read.execute = [](void* state, const Engine::Invocation&) {
            return Engine::Result{
                Engine::Status::Ok,
                std::to_string(static_cast<const CommandBattery*>(state)->charge)};
        };
        return commands.Register(change) && commands.Register(view) && commands.Register(read) &&
               commands.SealForTicks();
    }
};

TEST(DeveloperCommands, OnlyTickChangesAffectAuthorityAndReplayMatchesEveryBoundary) {
    CommandBattery live, replay;
    Engine::Registry commands, playback;
    ASSERT_TRUE(live.Register(commands));
    ASSERT_TRUE(replay.Register(playback));
    const Engine::Context reader{
        Engine::EntryPoint::Panel, Engine::Authority::Local, Engine::Permission::ReadOnly};
    const Engine::Context writer{Engine::EntryPoint::Console, Engine::Authority::Authoritative};
    const Engine::Context headless{Engine::EntryPoint::Headless, Engine::Authority::Authoritative};
    const auto initial = live.AuthorityHash();
    EXPECT_EQ(commands.Submit("battery.read", reader).status, Engine::Status::Ok);
    EXPECT_EQ(commands.Submit("battery.show", reader).status, Engine::Status::Denied);
    EXPECT_FALSE(live.visible);
    EXPECT_EQ(commands.Submit("battery.show").status, Engine::Status::Ok);
    EXPECT_TRUE(live.visible);
    EXPECT_EQ(commands.Submit("battery.adjust 2").status, Engine::Status::Denied);
    EXPECT_EQ(commands.Submit("battery.adjust 11", writer).status, Engine::Status::InvalidInput);
    EXPECT_EQ(commands.PendingCount(), 0u);
    const auto queued = commands.Submit("battery.adjust 10", writer);
    ASSERT_EQ(queued.status, Engine::Status::Queued);
    EXPECT_EQ(queued.tick, 1u);
    EXPECT_EQ(commands.Dispatch("battery.adjust", {"-4"}, headless), queued);
    EXPECT_FALSE(commands.ApplyTick(2).accepted);
    EXPECT_EQ(commands.PendingCount(), 2u);
    EXPECT_EQ(live.AuthorityHash(), initial);
    for (std::uint64_t tick = 1; tick <= 2; ++tick) {
        if (tick == 2) {
            const auto before = live.AuthorityHash();
            EXPECT_EQ(commands.Submit("battery.adjust 3", writer).tick, tick);
            EXPECT_EQ(commands.Submit("battery.read", reader).status, Engine::Status::Ok);
            EXPECT_EQ(live.AuthorityHash(), before);
        }
        const auto batch = commands.ApplyTick(tick);
        ASSERT_TRUE(batch.accepted);
        ASSERT_EQ(batch.entries.size(), tick == 1 ? 2u : 1u);
        EXPECT_FALSE(commands.ApplyTick(tick).accepted);
        EXPECT_EQ(live.last_tick, tick);
        EXPECT_FLOAT_EQ(live.charge, tick == 1 ? 6.0f : 9.0f);
        EXPECT_NE(live.AuthorityHash(), initial);
        for (const auto& entry : batch.entries) {
            ASSERT_EQ(entry.result.status, Engine::Status::Ok);
            ASSERT_EQ(entry.result.tick, tick);
            EXPECT_EQ(playback.Dispatch(entry.name, entry.arguments, headless).tick, tick);
        }
        const auto repeated = playback.ApplyTick(tick);
        ASSERT_TRUE(repeated.accepted);
        ASSERT_EQ(repeated.entries.size(), batch.entries.size());
        for (std::size_t i = 0; i < batch.entries.size(); ++i)
            EXPECT_EQ(repeated.entries[i].result, batch.entries[i].result);
        EXPECT_EQ(replay.AuthorityHash(), live.AuthorityHash());
        EXPECT_FALSE(replay.visible);
    }
}

TEST_F(ConsoleFixture, CanonicalAndSpacedCommandsShareContextValidationAndResults) {
    const auto& commands = console.Commands();
    const Engine::Context reader{
        Engine::EntryPoint::Headless, Engine::Authority::Local, Engine::Permission::ReadOnly};
    EXPECT_TRUE(commands.Dispatch("console.help", {"time.scale"}, reader).success);
    EXPECT_EQ(commands.Dispatch("render.debug", {"depth"}, reader).status, Engine::Status::Denied);
    EXPECT_EQ(commands.Dispatch("widget.hide", {"perf.hud"}, reader).status,
              Engine::Status::Denied);
    EXPECT_EQ(commands.Dispatch("bind", {"perf.gpu", "F12"}, reader).status,
              Engine::Status::Denied);
    EXPECT_EQ(commands
                  .Dispatch("time scale",
                            {"1"},
                            {Engine::EntryPoint::Panel, Engine::Authority::Authoritative})
                  .status,
              Engine::Status::Denied);
    EXPECT_EQ(commands.Dispatch("render.debug", {"depth\n"}).status, Engine::Status::InvalidInput);
    EXPECT_EQ(commands.Dispatch("widget hide", {"absent"}).status, Engine::Status::InvalidInput);
    EXPECT_TRUE(console.Widgets().Visible("perf.hud"));
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(saves, 0);
    const auto text = console.Submit("render debug-cycle");
    ASSERT_TRUE(text.success);
    EXPECT_EQ(commands.Dispatch("render.debug-cycle"), text);
    EXPECT_EQ(console.InvokeAction("render.debug-cycle"), text);
    EXPECT_EQ(commands.Dispatch("render.debug-cycle", {}, {Engine::EntryPoint::Headless}), text);
    EXPECT_EQ(effects, 4);
    EXPECT_EQ(last_effect, "render debug-cycle");
    const auto& history = commands.LocalCommands().History();
    ASSERT_GE(history.size(), 4u);
    auto record = history.end() - 4;
    for (const auto entry : {Engine::EntryPoint::Console,
                             Engine::EntryPoint::Panel,
                             Engine::EntryPoint::Shortcut,
                             Engine::EntryPoint::Headless}) {
        EXPECT_EQ(record->context.entry, entry);
        EXPECT_EQ(record->name, "render.debug-cycle");
        EXPECT_EQ(record->result, history.back().result);
        ++record;
    }
}

TEST(DeveloperCommands, InvalidAndDeniedRequestsSkipServiceQueriesAndUnavailableReportsWhy) {
    int probes = 0;
    DeveloperHost host;
    host.renderer_available = [&] {
        ++probes;
        return Availability{false, "No renderer"};
    };
    DeveloperConsole shell;
    shell.Initialize(std::move(host));
    const auto& commands = shell.Commands();
    EXPECT_EQ(commands.Submit("render wireframe").status, Engine::Status::InvalidInput);
    EXPECT_EQ(commands.Submit("render wireframe yes").status, Engine::Status::InvalidInput);
    EXPECT_EQ(commands
                  .Dispatch("render.wireframe",
                            {"true"},
                            {Engine::EntryPoint::Headless,
                             Engine::Authority::Local,
                             Engine::Permission::ReadOnly})
                  .status,
              Engine::Status::Denied);
    EXPECT_EQ(probes, 0);
    const auto refused = commands.Submit("render wireframe true");
    EXPECT_EQ(refused.status, Engine::Status::Unavailable);
    EXPECT_EQ(refused.message, "No renderer");
    EXPECT_EQ(probes, 1);
    EXPECT_NE(commands.Help("render.wireframe").find(refused.message), std::string::npos);
    const auto action = commands.Submit("widget show shader.reload");
    EXPECT_EQ(action.status, Engine::Status::Unavailable);
    EXPECT_FALSE(action.message.empty());
}

TEST_F(ConsoleFixture, CompletionIsSortedAndDoesNotExecuteOrWriteHistory) {
    const auto& commands = console.Commands();
    EXPECT_EQ(commands.Complete("log "), (std::vector<std::string>{"log clear", "log level"}));
    EXPECT_EQ(commands.Complete("log.l"), (std::vector<std::string>{"log.level"}));
    EXPECT_EQ(commands.Complete("render debug "),
              (std::vector<std::string>{"render debug albedo",
                                        "render debug depth",
                                        "render debug material",
                                        "render debug normal",
                                        "render debug off",
                                        "render debug position"}));
    EXPECT_EQ(commands.Complete("shader.watch t"), (std::vector<std::string>{"shader.watch true"}));
    EXPECT_EQ(commands.Complete("shader reload "),
              (std::vector<std::string>{"shader reload all", "shader reload terrain"}));
    EXPECT_EQ(commands.Complete("help time.sc"), (std::vector<std::string>{"help time.scale"}));
    EXPECT_EQ(commands.Complete("widget show perf."),
              (std::vector<std::string>{"widget show perf.gpu", "widget show perf.hud"}));
    EXPECT_EQ(commands.Complete("unbind time."),
              (std::vector<std::string>{
                  "unbind time.faster", "unbind time.reset", "unbind time.slower"}));
    EXPECT_TRUE(commands.Complete("render debug bad ").empty());
    EXPECT_TRUE(commands.Complete(std::string(4097, 'x')).empty());
    EXPECT_NE(commands.Help("time.scale").find("float 0..16"), std::string::npos);
    EXPECT_NE(commands.Help("help").find("read-only"), std::string::npos);
    EXPECT_TRUE(commands.LocalCommands().History().empty());
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(saves, 0);
}

TEST_F(ConsoleFixture, LogCommandsUseEngineValidationHistoryAndPreserveConsoleResults) {
    const auto& local = console.Commands().LocalCommands();
    EXPECT_EQ(local.Complete("log."), (std::vector<std::string>{"log.clear", "log.level"}));
    EXPECT_NE(local.Help("log.level").find("info"), std::string::npos);
    console.Log()->Push(LogSeverity::Info, "retained");
    const auto before = console.Log()->Snapshot().size();
    const auto invalid = console.Commands().Dispatch("log clear", {"extra"});
    EXPECT_FALSE(invalid.success);
    EXPECT_EQ(invalid.message, "Invalid arity: " + console.Commands().Help("log clear"));
    EXPECT_EQ(console.Log()->Snapshot().size(), before);
    const auto text = console.Submit("log level error");
    const auto panel = console.Commands().Dispatch("log level", {"error"});
    EXPECT_EQ(text.success, panel.success);
    EXPECT_EQ(text.message, panel.message);
    ASSERT_EQ(local.History().size(), 3u);
    EXPECT_EQ(local.History()[0].result.status, Engine::Status::InvalidInput);
    EXPECT_EQ(local.History()[1].context.entry, Engine::EntryPoint::Console);
    EXPECT_EQ(local.History()[2].context.entry, Engine::EntryPoint::Panel);
    EXPECT_EQ(local.History()[1].result, local.History()[2].result);
    EXPECT_FALSE(console.Log()->Snapshot().empty());
    EXPECT_TRUE(console.Commands().Dispatch("log clear").success);
    EXPECT_TRUE(console.Log()->Snapshot().empty());
    EXPECT_TRUE(console.Submit("log clear").success);
    EXPECT_TRUE(console.Log()->Snapshot().empty());
    EXPECT_EQ(effects, 0);
    EXPECT_EQ(saves, 0);
}

TEST(DeveloperCommands, LocalRegistrationRollbackAndShortcutContext) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    DeveloperCommandRegistry commands(widgets, bindings);
    int effects = 0;
    CommandDef definition{"test effect", "Local effect", {}, {}, [&](const CommandArguments&) {
                              ++effects;
                              return CommandResult{};
                          }};
    auto invalid = definition;
    for (const auto type :
         {ArgumentType::WidgetId, ArgumentType::ActionId, ArgumentType::KeyChord}) {
        invalid.arguments = {{"id", type}};
        EXPECT_FALSE(commands.RegisterLocal(invalid));
    }
    invalid.arguments = {{"choice", ArgumentType::Enum}};
    EXPECT_FALSE(commands.RegisterLocal(invalid));
    EXPECT_TRUE(commands.List().empty());
    EXPECT_TRUE(commands.LocalCommands().Complete("").empty());
    ASSERT_TRUE(commands.RegisterLocal(definition));
    EXPECT_FALSE(commands.RegisterLocal(definition));
    invalid = definition;
    invalid.name = "test.effect";
    EXPECT_FALSE(commands.RegisterLocal(invalid));
    EXPECT_EQ(commands.List().size(), 1u);
    invalid = definition;
    invalid.name = "test typed";
    invalid.arguments = {{"enabled", ArgumentType::Bool}, {"scale", ArgumentType::Float}};
    ASSERT_TRUE(commands.RegisterLocal(invalid));
    ASSERT_TRUE(bindings.Register({"test.action", std::nullopt}));
    ASSERT_TRUE(commands.BindAction("test.action", "test effect"));
    commands.Seal();
    EXPECT_FALSE(commands.RegisterLocal(definition));
    EXPECT_TRUE(commands.InvokeAction("test.action").success);
    EXPECT_EQ(effects, 1);
    ASSERT_EQ(commands.LocalCommands().History().size(), 1u);
    EXPECT_EQ(commands.LocalCommands().History().back().context.entry,
              Engine::EntryPoint::Shortcut);
    EXPECT_TRUE(commands.Submit("test typed true 1").success);
    EXPECT_FALSE(commands.Submit("test typed false 17").success);
    EXPECT_EQ(effects, 2);
}

TEST(DeveloperHistory, BoundariesDuplicatesBlankAndEditedDraftRestoration) {
    DeveloperHistory history;
    EXPECT_EQ(history.Up("draft"), "draft");
    EXPECT_EQ(history.Down(), "draft");
    history.Submit("  ");
    history.Submit("one");
    history.Submit("one");
    history.Submit("two");
    ASSERT_EQ(history.Entries().size(), 2u);
    EXPECT_EQ(history.Up("edited draft"), "two");
    EXPECT_EQ(history.Up("changed entry"), "one");
    EXPECT_EQ(history.Up(""), "one");
    EXPECT_EQ(history.Down(), "two");
    EXPECT_EQ(history.Down(), "edited draft");
    EXPECT_EQ(history.Down(), "edited draft");
    for (int i = 0; i < 140; ++i)
        history.Submit(std::to_string(i));
    ASSERT_EQ(history.Entries().size(), 128u);
    EXPECT_EQ(history.Entries().front(), "12");
    history.Submit(std::string(4097, 'x'));
    EXPECT_EQ(history.Entries().back(), "139");
}

TEST(DeveloperHistory, SuccessfulLinesSurviveRestartWithoutRunningOnLoad) {
    std::string saved;
    int calls = 0;
    DeveloperHost host;
    host.save_history = [&](const std::string& bytes) {
        saved = bytes;
        return true;
    };
    host.load_history = [&](std::string& bytes) {
        bytes = saved;
        return true;
    };
    host.execute = [&](const std::string&, const CommandArguments&) {
        ++calls;
        return CommandResult{};
    };
    DeveloperConsole first;
    first.Initialize(host);
    ASSERT_TRUE(first.Submit("time scale 2").success);
    ASSERT_FALSE(first.Submit("invalid command").success);
    ASSERT_TRUE(first.Submit("help \"time scale\"").success);
    ASSERT_TRUE(first.Submit("help \"time scale\"").success);
    EXPECT_EQ(first.History().Entries().size(), 3u);
    first.Shutdown();
    EXPECT_EQ(saved, "time scale 2\nhelp \"time scale\"\n");
    DeveloperConsole second;
    second.Initialize(host);
    EXPECT_EQ(second.History().Entries(),
              (std::vector<std::string>{"time scale 2", "help \"time scale\""}));
    EXPECT_TRUE(second.Commands().LocalCommands().History().empty());
    EXPECT_EQ(calls, 1);
    second.Shutdown();
}

TEST(DeveloperHistory, FileAndDraftAreBoundedAndMalformedLoadsAreAtomic) {
    DeveloperHistory history;
    constexpr auto width = DeveloperCommandRegistry::kInputLimit;
    for (std::size_t i = 0; i < DeveloperHistory::kLimit + 3; ++i)
        history.Submit(std::string(width, i % 2 == 0 ? 'a' : 'b'));
    EXPECT_EQ(history.RetainedBytes(), width * DeveloperHistory::kLimit);
    const auto bytes = history.Serialize();
    ASSERT_EQ(bytes.size(), DeveloperHistory::kFileLimit);
    DeveloperHistory loaded;
    ASSERT_TRUE(loaded.Restore(bytes));
    EXPECT_EQ(loaded.Up(std::string(width * 3, 'd')), history.Entries().back());
    EXPECT_EQ(loaded.RetainedBytes(), width * (DeveloperHistory::kLimit + 1));
    EXPECT_EQ(loaded.Down(), std::string(width, 'd'));
    EXPECT_FALSE(loaded.Restore(bytes + "x"));
    EXPECT_FALSE(loaded.Restore("valid\npartial"));
    EXPECT_FALSE(loaded.Restore(std::string("a\0b\n", 4)));
    EXPECT_FALSE(loaded.Restore(std::string(width + 1, 'a') + "\n"));
    std::string excess;
    for (std::size_t i = 0; i <= DeveloperHistory::kLimit; ++i)
        excess += "same\n";
    EXPECT_FALSE(loaded.Restore(excess));
    EXPECT_EQ(loaded.Serialize(), bytes);
}

TEST(DeveloperLog, RingWrapRetainsOnlyLivePayloadAndReportsIndividualTruncations) {
    DeveloperLogSink log;
    for (std::size_t i = 0; i < DeveloperLogSink::kRecordLimit * 2 + 5; ++i)
        log.Push(LogSeverity::Info, "a");
    const auto evicted = log.Evictions();
    EXPECT_EQ(evicted, DeveloperLogSink::kRecordLimit + 5);
    const std::string large(DeveloperLogSink::kMessageLimit + 1, 'x');
    constexpr auto count = DeveloperLogSink::kByteLimit / DeveloperLogSink::kMessageLimit;
    for (std::size_t i = 0; i < count; ++i)
        log.Push(LogSeverity::Warning, large);
    ASSERT_EQ(log.RetainedBytes(), DeveloperLogSink::kByteLimit);
    EXPECT_EQ(log.Evictions(), evicted + DeveloperLogSink::kRecordLimit);
    EXPECT_EQ(log.Truncations(), count);
    log.Push(LogSeverity::Error, "newest");
    const auto records = log.Snapshot();
    ASSERT_EQ(records.size(), count);
    EXPECT_TRUE(records.front().truncated);
    EXPECT_FALSE(records.back().truncated);
    EXPECT_EQ(records.back().message, "newest");
    EXPECT_EQ(records.back().sequence - records.front().sequence, count - 1);
    EXPECT_EQ(log.RetainedBytes(), (count - 1) * DeveloperLogSink::kMessageLimit + 6);
    EXPECT_LE(log.RetainedCapacity(), 2 * DeveloperLogSink::kByteLimit);
    log.Clear();
    EXPECT_EQ(log.RetainedCapacity(), 0u);
    EXPECT_EQ(log.RetainedBytes(), 0u);
    log.Push(LogSeverity::Info, "after clear");
    const auto after = log.Snapshot();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after.front().sequence, records.back().sequence + 1);
}

TEST(DeveloperLog, CountBytesTruncationSeverityTimestampSequenceAndNewestRetention) {
    DeveloperLogSink log;
    for (std::size_t i = 0; i < DeveloperLogSink::kRecordLimit + 7; ++i)
        log.Push(LogSeverity::Info, std::to_string(i));
    auto snapshot = log.Snapshot();
    ASSERT_EQ(snapshot.size(), DeveloperLogSink::kRecordLimit);
    EXPECT_EQ(log.Evictions(), 7u);
    EXPECT_EQ(snapshot.front().sequence, 8u);
    log.Clear();
    for (int i = 0; i < 70; ++i)
        log.Push(LogSeverity::Warning, std::string(8192, 'a'));
    EXPECT_EQ(log.RetainedBytes(), DeveloperLogSink::kByteLimit);
    EXPECT_EQ(log.Snapshot().size(), 64u);
    const auto timestamp = std::chrono::system_clock::time_point(std::chrono::seconds(123));
    log.Push(LogSeverity::Error, std::string(9000, 'b'), timestamp);
    snapshot = log.Snapshot(LogSeverity::Error);
    ASSERT_EQ(snapshot.size(), 1u);
    EXPECT_EQ(snapshot[0].message.size(), 8192u);
    EXPECT_EQ(snapshot[0].timestamp, timestamp);
    EXPECT_EQ(log.Truncations(), 1u);
    EXPECT_LE(log.RetainedBytes(), DeveloperLogSink::kByteLimit);
    EXPECT_TRUE(log.Snapshot(LogSeverity::Critical).empty());
}

TEST(DeveloperLog, ConcurrentProducersSnapshotsAndDetachment) {
    auto log = std::make_shared<DeveloperLogSink>();
    std::atomic<bool> start{false};
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t)
        producers.emplace_back([log, &start] {
            while (!start.load())
                std::this_thread::yield();
            for (int i = 0; i < 3000; ++i)
                log->Push(LogSeverity::Info, "record");
        });
    start = true;
    for (int i = 0; i < 8; ++i) {
        const auto records = log->Snapshot();
        EXPECT_LE(records.size(), 2048u);
    }
    log->Close();
    for (auto& producer : producers)
        producer.join();
    const auto records = log->Snapshot();
    log->Push(LogSeverity::Critical, "after teardown");
    EXPECT_EQ(log->Snapshot().size(), records.size());
    for (std::size_t i = 1; i < records.size(); ++i)
        EXPECT_LT(records[i - 1].sequence, records[i].sequence);
}

TEST_F(ConsoleFixture, ConsoleLogFilterClearAndSafeProducerLifetime) {
    auto producer = console.Log();
    producer->Push(LogSeverity::Trace, "retained");
    console.Submit("log level error");
    EXPECT_FALSE(producer->Snapshot().empty()); // display filter never changes ingestion
    console.Submit("log clear");
    EXPECT_TRUE(producer->Snapshot().empty());
    console.Shutdown();
    producer->Push(LogSeverity::Error, "detached");
    EXPECT_TRUE(producer->Snapshot().empty());
}

UiInputOwnership World() {
    UiInputOwnership state;
    state.in_world = true;
    return state;
}

void ExpectGlobalShortcut(DeveloperConsole& console, UiInputRouter& router, const char* id) {
    const auto chord = console.Bindings().Get(id);
    ASSERT_TRUE(chord.has_value());
    if (!chord.has_value())
        return;
    const unsigned scope = router.WorldShortcutsAllowed() ? Gameplay : Global;
    const auto matched = console.Bindings().Match(*chord, 1, scope);
    ASSERT_TRUE(matched.has_value());
    if (!matched.has_value())
        return;
    EXPECT_EQ(*matched, id);
    ASSERT_EQ(router.Key(chord->key, 1, false, true), KeyRoute::DeveloperShortcut);
    EXPECT_TRUE(console.InvokeAction(*matched).success);
    EXPECT_TRUE(console.Widgets().Visible(id));
    EXPECT_EQ(router.Character('x'), InputOwner::Unfocused);
    EXPECT_EQ(router.Key(chord->key, 2, false, true), KeyRoute::Ignore);
    router.Key(chord->key, 0, false, false);
    ASSERT_EQ(router.Key(chord->key, 1, false, true), KeyRoute::DeveloperShortcut);
    EXPECT_TRUE(console.InvokeAction(*matched).success);
    EXPECT_FALSE(console.Widgets().Visible(id));
    router.Key(chord->key, 0, false, false);
}

TEST_F(ConsoleFixture, GlobalShortcutsOpenAndClosePanelsFromMenusAndPausedScreens) {
    // Main menu, focused menu control, and an in-world pause screen.
    for (const int screen : {0, 1, 2}) {
        UiInputRouter router;
        UiInputOwnership state;
        state.in_world = screen == 2;
        state.rml_interaction = screen != 0;
        router.SetOwnership(state);
        EXPECT_EQ(router.Owner(), InputOwner::RmlUi);
        EXPECT_FALSE(router.WorldShortcutsAllowed());
        for (const auto* id : {"world.generation", "perf.gpu"})
            ExpectGlobalShortcut(console, router, id);
        for (const int key : {91, 93, 92}) {
            const auto shortcut = console.Bindings().Match({key, 0}, 1, Global);
            EXPECT_FALSE(shortcut.has_value());
            EXPECT_EQ(router.Key(key, 1, false, shortcut.has_value()), KeyRoute::RmlUi);
            router.Key(key, 0, false, false);
        }
        EXPECT_EQ(router.Key(65, 1, false, false), KeyRoute::RmlUi);
        EXPECT_EQ(router.Character('a'), InputOwner::RmlUi);
        EXPECT_FALSE(router.GameplayAllowed());
    }
}

TEST(DeveloperRouting, GlobalShortcutsRespectCaptureTextAndFocusInMenusAndPausedScreens) {
    for (const bool in_world : {false, true}) {
        UiInputRouter router;
        UiInputOwnership state;
        state.in_world = in_world;
        state.rml_interaction = true;
        state.binding_capture = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(296, 1, false, true), KeyRoute::Capture);
        router.Key(296, 0, false, false);
        state.binding_capture = false;
        state.rml_text_input = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(296, 1, false, true), KeyRoute::RmlUi);
        router.Key(296, 0, false, false);
        state.rml_text_input = false;
        state.imgui_text_input = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(296, 1, false, true), KeyRoute::Developer);
        router.Key(296, 0, false, false);
        state.imgui_text_input = false;
        state.window_focused = false;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(296, 1, false, true), KeyRoute::Ignore);
    }
}

TEST(DeveloperRouting, DeveloperPanelsRetainWorldShortcutContext) {
    UiInputRouter router;
    auto state = World();
    router.SetOwnership(state);
    EXPECT_TRUE(router.WorldShortcutsAllowed());
    state.interactive_panel = true;
    state.imgui_keyboard = true;
    router.SetOwnership(state);
    EXPECT_TRUE(router.WorldShortcutsAllowed());
    EXPECT_FALSE(router.GameplayAllowed());
    state.in_world = false;
    router.SetOwnership(state);
    EXPECT_FALSE(router.WorldShortcutsAllowed());
}

TEST(DeveloperRouting, CapturedTypingBlocksEveryGameplayPollAndTimeShortcut) {
    UiInputRouter router;
    auto state = World();
    router.SetOwnership(state);
    state.console_open = true;
    state.imgui_text_input = true;
    router.SetOwnership(state);
    for (const int key : {87, 32, 70, 71, 72, 74, 82, 84, 257, 91, 93, 92}) {
        EXPECT_EQ(router.Key(key, 1, false, key >= 91 && key <= 93), KeyRoute::Developer);
        EXPECT_FALSE(router.GameplayKeyAllowed(key));
    }
    EXPECT_FALSE(router.GameplayMouseAllowed());
    EXPECT_FALSE(router.CursorCaptured());
    state.console_open = false;
    state.imgui_text_input = false;
    router.SetOwnership(state);
    EXPECT_FALSE(router.GameplayKeyAllowed(87));
    EXPECT_EQ(router.Key(87, 2, false, false), KeyRoute::Ignore);
    router.Key(87, 0, false, false);
    EXPECT_TRUE(router.GameplayKeyAllowed(87));
    EXPECT_EQ(router.Key(87, 1, false, false), KeyRoute::Gameplay);
}

void ExpectPreviewMouseBlocked(UiInputOwnership ownership) {
    UiInputRouter router;
    router.SetOwnership(ownership);
    MenuPreviewState preview;
    preview.dragging = true;
    preview.lastCursorX = 120.0;
    preview.lastCursorY = 80.0;
    EXPECT_FALSE(preview.UpdateInputOwnership(router));
    EXPECT_FALSE(preview.dragging);
    EXPECT_DOUBLE_EQ(preview.lastCursorX, 120.0);
    EXPECT_DOUBLE_EQ(preview.lastCursorY, 80.0);
    router.SetOwnership({});
    EXPECT_TRUE(preview.UpdateInputOwnership(router));
    EXPECT_FALSE(preview.dragging); // Returning ownership does not resume the old drag.
}

TEST(DeveloperRouting, PreviewMouseOwnershipCancelsDragForDeveloperUiAndFocusLoss) {
    UiInputRouter router;
    MenuPreviewState preview;
    EXPECT_TRUE(preview.UpdateInputOwnership(router));
    preview.dragging = true;
    EXPECT_TRUE(preview.UpdateInputOwnership(router));
    EXPECT_TRUE(preview.dragging);
    for (const auto flag : {&UiInputOwnership::console_open,
                            &UiInputOwnership::interactive_panel,
                            &UiInputOwnership::binding_capture,
                            &UiInputOwnership::imgui_mouse,
                            &UiInputOwnership::imgui_keyboard,
                            &UiInputOwnership::imgui_text_input}) {
        UiInputOwnership ownership;
        ownership.*flag = true;
        ExpectPreviewMouseBlocked(ownership);
    }
    UiInputOwnership unfocused;
    unfocused.window_focused = false;
    ExpectPreviewMouseBlocked(unfocused);
}

TEST(DeveloperRouting, CaptureToggleEscapePriorityRepeatAndUnicodeDelivery) {
    UiInputRouter router;
    auto state = World();
    state.binding_capture = true;
    state.console_open = true;
    router.SetOwnership(state);
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::Capture);
    EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::Capture);
    router.Key(290, 0, false, false);
    router.Key(256, 0, false, false);
    state.binding_capture = false;
    router.SetOwnership(state);
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::ConsoleToggle);
    EXPECT_EQ(router.Key(290, 2, true, true), KeyRoute::Ignore);
    EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::DeveloperEscape);
    EXPECT_EQ(router.Character(0x1f33f), InputOwner::Developer);
    EXPECT_EQ(router.Character(0xd800), InputOwner::Unfocused);
    EXPECT_EQ(router.Character(0x110000), InputOwner::Unfocused);
    state.console_open = false;
    state.rml_interaction = true;
    router.SetOwnership(state);
    EXPECT_EQ(router.Character(0x00e9), InputOwner::RmlUi);
    EXPECT_EQ(router.Key(65, 1, false, false), KeyRoute::RmlUi);
}

TEST(DeveloperRouting, TimeKeysStayWithGameplayAndPressVersusRepeat) {
    DeveloperConsole console;
    console.Initialize({});
    EXPECT_FALSE(console.Bindings().Match({91, 0}, 1, FreeCamera));
    EXPECT_FALSE(console.Bindings().Match({93, 0}, 1, FreeCamera));
    EXPECT_TRUE(console.Bindings().Match({91, 0}, 1, Gameplay));
    EXPECT_TRUE(console.Bindings().Match({93, 0}, 1, Gameplay));
    EXPECT_TRUE(console.Bindings().Match({92, 0}, 1, FreeCamera));
    EXPECT_FALSE(console.Bindings().Match({91, 0}, 2, Gameplay));
    UiInputRouter router;
    router.SetOwnership(World());
    EXPECT_EQ(router.Key(91, 1, false, false), KeyRoute::Gameplay);
    EXPECT_EQ(router.Key(91, 2, false, false), KeyRoute::Gameplay);
}

TEST_F(ConsoleFixture, FreeCameraInvokesAReboundReset) {
    std::string error;
    ASSERT_TRUE(console.Bindings().Rebind("time.slower", std::nullopt, error));
    ASSERT_TRUE(console.Bindings().Rebind("time.reset", KeyChord{91, 0}, error));
    console.Bindings().Validate();
    EXPECT_FALSE(console.Bindings().Match({93, 0}, 1, FreeCamera))
        << "time.faster is gameplay only";
    const auto shortcut = console.Bindings().Match({91, 0}, 1, FreeCamera);
    ASSERT_EQ(shortcut, std::optional<std::string>("time.reset"));
    UiInputRouter router;
    router.SetOwnership(World());
    ASSERT_EQ(DispatchDeveloperKey(&console, &router, 91, 1, 0, FreeCamera),
              KeyRoute::DeveloperShortcut);
    EXPECT_EQ(effects, 1);
    EXPECT_EQ(last_effect, "time reset");
    EXPECT_EQ(router.Character('['), InputOwner::Unfocused);
    EXPECT_FALSE(console.Bindings().Match({91, 0}, 2, FreeCamera));
    EXPECT_EQ(DispatchDeveloperKey(&console, &router, 91, 2, 0, FreeCamera), KeyRoute::Ignore);
    EXPECT_EQ(effects, 1);
}

TEST(DeveloperBindings, SavedConflictsUseRegistrationOrderAndPreserveUnknownRecords) {
    DeveloperBindings bindings;
    ASSERT_TRUE(bindings.Register({"z.first", KeyChord{290, 0}, Gameplay}));
    ASSERT_TRUE(bindings.Register({"a.second", KeyChord{291, 0}, Gameplay}));
    ASSERT_TRUE(bindings.Register({"keep.default", KeyChord{292, 0}, Gameplay}));
    ASSERT_TRUE(bindings.Register({"explicit.unbound", KeyChord{293, 0}, Gameplay}));
    std::vector<std::string> warnings;
    bindings.conflict_reported = [&](const std::string& message) {
        warnings.push_back(message);
    };
    const std::map<std::string, luminumbra::core::DeveloperBindingSetting> saved{
        {"a.second", {294, 0}},
        {"explicit.unbound", {-1, 0}},
        {"unknown", {295, 2}},
        {"z.first", {294, 0}}};
    bindings.ApplySaved(saved);
    EXPECT_EQ(bindings.Get("z.first"), (KeyChord{294, 0}));
    EXPECT_FALSE(bindings.Get("a.second"));
    EXPECT_EQ(bindings.Get("keep.default"), (KeyChord{292, 0}));
    EXPECT_FALSE(bindings.Get("explicit.unbound"));
    EXPECT_FALSE(bindings.Contains("unknown"));
    EXPECT_EQ(saved.at("unknown").key, 295);
    EXPECT_EQ(saved.at("unknown").mods, 2);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings.front().find("a.second unbound: Conflicts with z.first"), std::string::npos);
    EXPECT_EQ(bindings.Match({294, 0}, 1, Gameplay), std::optional<std::string>("z.first"));
}

TEST(DeveloperRouting, OverlappingPanelsImmediateCaptureCursorEscapeAndTransitions) {
    DeveloperConsole console;
    console.Initialize({});
    UiInputRouter router;
    auto state = World();
    router.SetOwnership(state);
    EXPECT_TRUE(router.CursorCaptured());
    router.Key(70, 1, false, false);
    console.SetOpen(true);
    console.Widgets().SetVisible("console.help", true);
    state.console_open = console.IsOpen();
    state.interactive_panel = console.Widgets().HasInteractivePanel();
    const auto revision = router.Revision();
    EXPECT_TRUE(router.SetOwnership(state));
    EXPECT_GT(router.Revision(), revision);
    EXPECT_FALSE(router.GameplayKeyAllowed(70));
    EXPECT_FALSE(router.CursorCaptured());
    EXPECT_TRUE(console.CloseTopInteraction());
    EXPECT_TRUE(console.IsOpen());
    state.interactive_panel = console.Widgets().HasInteractivePanel();
    router.SetOwnership(state);
    EXPECT_FALSE(router.CursorCaptured());
    EXPECT_TRUE(console.CloseTopInteraction());
    EXPECT_FALSE(console.IsOpen());
    state.console_open = false;
    router.SetOwnership(state);
    EXPECT_TRUE(router.CursorCaptured());
    EXPECT_FALSE(router.GameplayKeyAllowed(70));
    router.Key(70, 0, false, false);
    EXPECT_TRUE(router.GameplayKeyAllowed(70));
    state.in_world = false;
    router.SetOwnership(state);
    EXPECT_EQ(router.Owner(), InputOwner::RmlUi);
    EXPECT_FALSE(router.CursorCaptured());
    state.in_world = true;
    state.window_focused = false;
    router.SetOwnership(state);
    EXPECT_EQ(router.Key(87, 1, false, false), KeyRoute::Ignore);
    state.window_focused = true;
    router.SetOwnership(state);
    EXPECT_FALSE(router.GameplayKeyAllowed(87));
    router.Key(87, 0, false, false);
    EXPECT_TRUE(router.CursorCaptured());
}

TEST(DeveloperLog, DispatcherAttachDetachAgainstConcurrentLoggerCallsAndFlushes) {
    class Target final : public spdlog::sinks::base_sink<std::mutex> {
    public:
        DeveloperLogSink records;

    protected:
        void sink_it_(const spdlog::details::log_msg& message) override {
            records.Push(LogSeverity::Info,
                         std::string(message.payload.data(), message.payload.size()));
        }
        void flush_() override {}
    };
    auto dispatcher = std::make_shared<LogDispatcherSink>();
    spdlog::logger logger("dispatcher-test", dispatcher);
    std::atomic<bool> start{false};
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t)
        producers.emplace_back([&] {
            while (!start.load())
                std::this_thread::yield();
            for (int i = 0; i < 3000; ++i) {
                logger.info("record {}", i);
                logger.flush();
            }
        });
    start = true;
    for (int i = 0; i < 1000; ++i) {
        auto target = std::make_shared<Target>();
        dispatcher->Attach(target);
        logger.info("attached");
        EXPECT_FALSE(target->records.Snapshot().empty());
        dispatcher->Detach(target);
        const auto records = target->records.Snapshot();
        logger.info("detached");
        EXPECT_EQ(target->records.Snapshot().size(), records.size());
    }
    for (auto& producer : producers)
        producer.join();
    auto old = std::make_shared<Target>();
    auto current = std::make_shared<Target>();
    dispatcher->Attach(old);
    dispatcher->Attach(current);
    dispatcher->Detach(old); // stale owner must not detach a replacement
    logger.info("replacement");
    EXPECT_EQ(current->records.Snapshot().size(), 1u);
    EXPECT_TRUE(old->records.Snapshot().empty());
    ASSERT_EQ(logger.sinks().size(), 1u);
    EXPECT_EQ(logger.sinks().front(), dispatcher);
    dispatcher->Detach(current);
}

TEST(DeveloperLog, OversizedAndReservedProducerCapacityIsNeverRetained) {
    DeveloperLogSink log;
    std::string oversized(4 * DeveloperLogSink::kByteLimit, 'x');
    log.Push(LogSeverity::Info, std::move(oversized));
    ASSERT_EQ(log.Snapshot().size(), 1u);
    EXPECT_EQ(log.RetainedBytes(), DeveloperLogSink::kMessageLimit);
    EXPECT_LE(log.RetainedCapacity(), 2 * DeveloperLogSink::kMessageLimit);
    EXPECT_EQ(log.Truncations(), 1u);
    log.Clear();
    for (int i = 0; i < 32; ++i) {
        std::string reserved = "short";
        reserved.reserve(4 * DeveloperLogSink::kByteLimit);
        log.Push(LogSeverity::Info, std::move(reserved));
    }
    EXPECT_EQ(log.RetainedBytes(), 32u * 5u);
    EXPECT_LE(log.RetainedCapacity(), 32u * 32u);
    EXPECT_EQ(log.Truncations(), 1u);
}

TEST(DeveloperWidgets, CompleteAdaptersShareRowsCommandsShortcutsAndCloseButtons) {
    DeveloperWidgetServices services;
    std::map<std::string, int> draws, availability;
    for (const auto& def : BuiltinDeveloperWidgets()) {
        const auto id = def.id;
        services[id] = {[&, id] {
                            ++availability[id];
                            return Availability{};
                        },
                        [&, id](DeveloperFrameAdapter&) {
                            ++draws[id];
                        }};
    }
    DeveloperConsole console;
    console.Initialize({}, RegisterDeveloperWidgets(services));
    DeveloperFrameAdapter frame;
    frame.draw = [&](const WidgetDef&, const DrawFn& contents) {
        contents(frame);
    };
    ASSERT_EQ(console.Widgets().List().size(), 23u);
    console.Widgets().DrawVisible(frame, Presentation::PassiveOverlay);
    EXPECT_EQ(draws["perf.hud"], 1);
    EXPECT_EQ(draws["runtime.time_indicator"], 1);
    for (const auto& def : console.Widgets().List()) {
        if (def.id == "console.help")
            continue;
        EXPECT_EQ(static_cast<bool>(def.draw), def.presentation != Presentation::ActionOnly);
        EXPECT_TRUE(def.available || services.contains(def.id));
        if (!def.default_visible) {
            EXPECT_EQ(draws[def.id], 0);
            EXPECT_EQ(availability[def.id], 0);
        }
    }
    for (const auto& id : {"perf.gpu", "world.generation", "client.settings", "render.shaders"}) {
        EXPECT_TRUE(console.Submit(std::string("widget show ") + id).success);
        EXPECT_TRUE(console.Widgets().Visible(id));
        console.Widgets().DrawVisible(frame, Presentation::ConsolePanel);
        EXPECT_EQ(draws[id], 1);
        EXPECT_TRUE(console.Widgets().SetVisible(id, false)); // shared window close operation
        EXPECT_FALSE(console.Widgets().Visible(id));
        const auto chord = console.Bindings().Get(id);
        ASSERT_TRUE(chord.has_value());
        if (!chord.has_value())
            return;
        const auto shortcut = console.Bindings().Match(*chord, 1, Gameplay);
        ASSERT_TRUE(shortcut.has_value());
        if (!shortcut.has_value())
            return;
        UiInputRouter router;
        router.SetOwnership(World());
        ASSERT_EQ(router.Key(chord->key, 1, false, true), KeyRoute::DeveloperShortcut);
        EXPECT_TRUE(console.InvokeAction(*shortcut).success);
        EXPECT_TRUE(console.Widgets().Visible(id));
        EXPECT_TRUE(console.Widgets().HasInteractivePanel());
        auto ownership = World();
        ownership.interactive_panel = true;
        router.SetOwnership(ownership);
        EXPECT_EQ(router.Key(chord->key, 2, false, true), KeyRoute::Ignore);
        router.Key(chord->key, 0, false, false);
        EXPECT_EQ(router.Key(chord->key, 1, false, true), KeyRoute::DeveloperShortcut);
        EXPECT_TRUE(console.InvokeAction(*shortcut).success);
        EXPECT_FALSE(console.Widgets().Visible(id));
        const int before = draws[id], queries = availability[id];
        console.Widgets().DrawVisible(frame, Presentation::ConsolePanel);
        EXPECT_EQ(draws[id], before);
        EXPECT_EQ(availability[id], queries);
    }
}

TEST(DeveloperWidgets, EveryModuleCanRebindUnbindAndResetWithoutDuplicateVisibilityBindings) {
    DeveloperWidgetServices services;
    for (const auto& def : BuiltinDeveloperWidgets())
        services[def.id] = {{}, [](DeveloperFrameAdapter&) {
                            }};
    DeveloperHost host;
    host.renderer_available = [] {
        return Availability{};
    };
    host.execute = [](const std::string&, const CommandArguments&) {
        return CommandResult{};
    };
    DeveloperConsole console;
    console.Initialize(std::move(host), RegisterDeveloperWidgets(services));
    int key = 65;
    for (const auto& def : console.Widgets().List()) {
        const bool panel = def.presentation != Presentation::ActionOnly;
        EXPECT_EQ(console.Submit("widget show " + def.id).success, panel);
        EXPECT_EQ(console.Widgets().Visible(def.id), panel);
        EXPECT_EQ(console.Submit("widget hide " + def.id).success, panel);
        EXPECT_FALSE(console.Widgets().Visible(def.id));
        for (const auto& binding : def.BindingDefinitions()) {
            std::string error;
            const KeyChord chord{key++, 2};
            EXPECT_TRUE(console.Bindings().Rebind(binding.id, chord, error)) << error;
            const auto matched = console.Bindings().Match(chord, 1, Gameplay);
            ASSERT_TRUE(matched.has_value());
            if (!matched.has_value())
                return;
            EXPECT_EQ(*matched, binding.id);
            EXPECT_TRUE(console.InvokeAction(*matched).success);
            EXPECT_EQ(console.Widgets().Visible(def.id), panel && def.shortcuts.empty());
            if (panel) {
                EXPECT_TRUE(console.Submit("widget toggle " + def.id).success);
                console.Widgets().SetVisible(def.id, false);
            }
            EXPECT_TRUE(console.Submit("unbind " + binding.id).success);
            EXPECT_FALSE(console.Bindings().Get(binding.id));
        }
    }
    for (const auto* id : {"render.debug_views", "render.wireframe", "runtime.time"})
        EXPECT_FALSE(console.Bindings().Contains(id));
    console.Widgets().RestoreDefaults();
    for (const auto& def : console.Widgets().List()) {
        EXPECT_EQ(console.Widgets().Visible(def.id), def.default_visible);
        for (const auto& binding : def.BindingDefinitions())
            EXPECT_EQ(console.Bindings().Get(binding.id), binding.default_binding);
    }
}

TEST(DeveloperWidgets, MissingServicesStayListedAndResolveCurrentOwners) {
    int current = 1, observed = 0;
    DeveloperWidgetServices services;
    services["player.state"] = {[&] { return Availability{current != 0, "No player"}; },
                                [&](DeveloperFrameAdapter&) {
                                    observed = current;
                                }};
    DeveloperConsole console;
    console.Initialize({}, RegisterDeveloperWidgets(services));
    EXPECT_EQ(console.Widgets().List().size(), 23u);
    const auto* missing = console.Widgets().Find("perf.gpu");
    ASSERT_NE(missing, nullptr);
    EXPECT_FALSE(missing->available().available);
    EXPECT_FALSE(missing->available().reason.empty());
    EXPECT_TRUE(console.InvokeAction("perf.gpu").success);
    EXPECT_FALSE(console.Widgets().HasInteractivePanel());
    DeveloperFrameAdapter frame;
    frame.draw = [&](const WidgetDef&, const DrawFn& contents) {
        contents(frame);
    };
    console.Widgets().SetVisible("player.state", true);
    console.Widgets().DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(observed, 1);
    current = 0;
    console.Widgets().DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(observed, 1);
    current = 2;
    console.Widgets().DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_EQ(observed, 2);
}

TEST(UiInputRouter, ExternalDebuggerBlocksGameplayAndRetainsDeveloperEscapeOrdering) {
    UiInputRouter router;
    auto ownership = World();
    ownership.rml_debugger = ownership.rml_interaction = true;
    router.SetOwnership(ownership);
    EXPECT_EQ(router.Owner(), InputOwner::RmlUi);
    EXPECT_FALSE(router.GameplayAllowed());
    EXPECT_FALSE(router.GameplayMouseAllowed());
    EXPECT_FALSE(router.CursorCaptured());
    EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::DeveloperEscape);
    EXPECT_EQ(router.Key(290, 1, true, false), KeyRoute::ConsoleToggle);
    ownership.console_open = true;
    router.SetOwnership(ownership);
    EXPECT_EQ(router.Owner(), InputOwner::Developer);
}

TEST(DeveloperBindings, CompleteDefaultsValidateAtStartupAndResetWithGameplayWinning) {
    DeveloperConsole console;
    DeveloperHost host;
    host.save = [] {
        return true;
    };
    console.Initialize(std::move(host));
    int changes = 0;
    console.Bindings().changed = [&] {
        ++changes;
    };
    console.Bindings().external_conflict = [](KeyChord chord, unsigned) {
        return chord.key == 294 ? "Conflicts with gameplay: MoveForward" : "";
    };
    console.Bindings().Validate();
    EXPECT_FALSE(console.Bindings().Get("shader.reload"));
    EXPECT_EQ(console.Bindings().Get("console.toggle"), (KeyChord{290, 0}));
    EXPECT_EQ(changes, 1);
    const auto warning = console.Log()->Snapshot(LogSeverity::Warning);
    ASSERT_EQ(warning.size(), 1u);
    EXPECT_NE(warning[0].message.find("shader.reload"), std::string::npos);
    EXPECT_NE(warning[0].message.find("F5"), std::string::npos);
    EXPECT_NE(warning[0].message.find("unbound"), std::string::npos);
    EXPECT_NE(warning[0].message.find("MoveForward"), std::string::npos);
    std::string error;
    ASSERT_TRUE(console.Bindings().Rebind("shader.reload", KeyChord{301, 0}, error));
    EXPECT_TRUE(console.Submit("settings defaults developer").success);
    EXPECT_FALSE(console.Bindings().Get("shader.reload"));
    EXPECT_FALSE(console.Bindings().Match({294, 0}, 1, Gameplay));
    EXPECT_EQ(console.Log()->Snapshot(LogSeverity::Warning).size(), 2u);
    console.Bindings().Validate();
    EXPECT_EQ(console.Log()->Snapshot(LogSeverity::Warning).size(), 2u);
}

TEST(DeveloperBindings, ResetDuringDrawAlsoValidatesDefaultsAndReservations) {
    DeveloperBindings bindings;
    DeveloperWidgetRegistry widgets(bindings);
    int warnings = 0;
    WidgetDef def;
    def.id = "panel";
    def.default_visible = true;
    def.default_binding = KeyChord{294, 0};
    def.draw = [&](DeveloperFrameAdapter&) {
        widgets.RestoreDefaults();
    };
    ASSERT_TRUE(widgets.Register(def));
    bindings.conflict_reported = [&](const std::string&) {
        ++warnings;
    };
    bindings.Reserve({294, 0}, Gameplay, "gameplay");
    DeveloperFrameAdapter frame;
    widgets.DrawVisible(frame, Presentation::ConsolePanel);
    EXPECT_FALSE(bindings.Get("panel"));
    EXPECT_EQ(warnings, 1);
}

TEST(DeveloperRouting, CallbackSequencePreservesPrintableRmlTextAndSuppressesToggleCharacters) {
    DeveloperConsole console;
    console.Initialize({});
    std::string error;
    ASSERT_TRUE(console.Bindings().Rebind("console.toggle", KeyChord{96, 0}, error));
    UiInputRouter router;
    auto state = World();
    state.rml_interaction = true;
    state.rml_text_input = true;
    state.imgui_keyboard = true; // stale backend capture cannot override explicit RmlUi typing
    router.SetOwnership(state);
    // Same key -> ownership refresh -> char route used by the application callbacks.
    EXPECT_EQ(router.Key(96, 1, true, true), KeyRoute::RmlUi);
    router.SetOwnership(state);
    EXPECT_EQ(router.Character('`'), InputOwner::RmlUi);
    EXPECT_FALSE(console.IsOpen());
    EXPECT_EQ(router.Key(96, 2, true, false), KeyRoute::RmlUi);
    EXPECT_EQ(router.Character('`'), InputOwner::RmlUi);
    router.Key(96, 0, true, false);
    state.rml_text_input = false; // a button has focus instead
    router.SetOwnership(state);
    ASSERT_EQ(router.Key(96, 1, true, true), KeyRoute::ConsoleToggle);
    console.InvokeAction("console.toggle");
    state.console_open = console.IsOpen();
    router.SetOwnership(state);
    EXPECT_EQ(router.Character('`'), InputOwner::Unfocused);      // no UI backend receives it
    EXPECT_EQ(router.Key(96, 2, false, false), KeyRoute::Ignore); // modifier changed while held
    EXPECT_EQ(router.Character('`'), InputOwner::Unfocused);
    router.Key(96, 0, true, false);
    EXPECT_EQ(router.Key(65, 1, false, false), KeyRoute::Developer);
    EXPECT_EQ(router.Character('a'), InputOwner::Developer); // ordinary console typing
    ASSERT_EQ(router.Key(96, 1, true, true), KeyRoute::ConsoleToggle);
    console.InvokeAction("console.toggle");
    state.console_open = console.IsOpen();
    router.SetOwnership(state);
    EXPECT_EQ(router.Character('`'), InputOwner::Unfocused); // closing toggle also suppressed
    router.Key(96, 0, true, false);
    ASSERT_TRUE(console.Bindings().Rebind("console.toggle", KeyChord{290, 0}, error));
    state.rml_text_input = true;
    router.SetOwnership(state);
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::ConsoleToggle); // F1 still available
}

TEST(DeveloperRouting, PrintableTogglePreservesImGuiAndRmlTextEntry) {
    // ImGui panel, console input, and RmlUi field.
    for (const int text_owner : {0, 1, 2}) {
        for (const int key : {96, 75, 320}) {
            DeveloperConsole console;
            console.Initialize({});
            std::string error;
            ASSERT_TRUE(console.Bindings().Rebind("console.toggle", KeyChord{key, 0}, error));
            UiInputRouter router;
            auto state = World();
            state.interactive_panel = text_owner == 0;
            state.console_open = text_owner == 1;
            state.imgui_text_input = text_owner != 2;
            state.rml_text_input = text_owner == 2;
            state.rml_interaction = text_owner == 2;
            router.SetOwnership(state);
            const auto route = text_owner == 2 ? KeyRoute::RmlUi : KeyRoute::Developer;
            const auto owner = text_owner == 2 ? InputOwner::RmlUi : InputOwner::Developer;
            const unsigned int character = key == 96 ? '`' : (key == 75 ? 'k' : '0');
            EXPECT_EQ(DispatchDeveloperKey(&console, &router, key, 1, 0, Gameplay), route);
            router.SetOwnership(state); // Character callbacks refresh ownership too.
            EXPECT_EQ(router.Character(character), owner);
            EXPECT_EQ(DispatchDeveloperKey(&console, &router, key, 2, 0, Gameplay), route);
            EXPECT_EQ(router.Character(character), owner);
            EXPECT_EQ(DispatchDeveloperKey(&console, &router, key, 0, 0, Gameplay),
                      KeyRoute::Ignore);
            EXPECT_EQ(DispatchDeveloperKey(&console, &router, key, 1, 0, Gameplay), route);
            EXPECT_EQ(router.Character(character), owner);
        }
    }
}

TEST(DeveloperRouting, PrintableToggleOutsideTextEntryStillTogglesAndSuppressesCharacters) {
    for (const int ui_owner : {0, 1, 2}) {
        UiInputRouter router;
        auto state = World();
        state.interactive_panel = ui_owner == 1;
        state.rml_interaction = ui_owner == 2;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(96, 1, true, true), KeyRoute::ConsoleToggle);
        state.console_open = true;
        state.imgui_text_input = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Character('`'), InputOwner::Unfocused);
        // A consumed press stays consumed after text ownership or modifiers change.
        EXPECT_EQ(router.Key(96, 2, false, false), KeyRoute::Ignore);
        EXPECT_EQ(router.Character('`'), InputOwner::Unfocused);
        router.Key(96, 0, false, false);
        EXPECT_EQ(router.Key(96, 1, true, true), KeyRoute::Developer);
        EXPECT_EQ(router.Character('`'), InputOwner::Developer);
    }
}

TEST(DeveloperRouting, FunctionKeyToggleRemainsAvailableDuringImGuiAndRmlTextEntry) {
    for (const bool rml_text_input : {false, true}) {
        UiInputRouter router;
        auto state = World();
        state.imgui_text_input = !rml_text_input;
        state.rml_text_input = rml_text_input;
        state.rml_interaction = rml_text_input;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::ConsoleToggle); // F1
        EXPECT_EQ(router.Key(290, 2, true, true), KeyRoute::Ignore);
        router.Key(290, 0, false, false);
        state.console_open = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::DeveloperEscape);
        state.binding_capture = true;
        router.SetOwnership(state);
        EXPECT_EQ(router.Key(96, 1, true, true), KeyRoute::Capture);
        EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::Capture);
    }
}

void ExpectPanelShortcut(DeveloperConsole& console, UiInputRouter& router, const char* id) {
    const auto chord = console.Bindings().Get(id);
    ASSERT_TRUE(chord.has_value());
    if (!chord.has_value())
        return;
    const auto matched = console.Bindings().Match(*chord, 1, Gameplay);
    ASSERT_TRUE(matched.has_value());
    if (!matched.has_value())
        return;
    ASSERT_EQ(router.Key(chord->key, 1, false, true), KeyRoute::DeveloperShortcut) << id;
    EXPECT_TRUE(console.InvokeAction(*matched).success) << id;
    EXPECT_EQ(router.Character(static_cast<unsigned>(chord->key)), InputOwner::Unfocused);
    EXPECT_EQ(router.Key(chord->key, 2, false, true), KeyRoute::Ignore);
    router.Key(chord->key, 0, false, false);
    EXPECT_FALSE(router.GameplayAllowed());
}

TEST_F(ConsoleFixture, PanelOwnershipAllowsDeveloperActionsAndReboundPanelClose) {
    UiInputRouter router;
    auto state = World();
    state.interactive_panel = true;
    state.imgui_keyboard = true;
    router.SetOwnership(state);
    for (const auto* id : {"shader.reload",
                           "render.debug-cycle",
                           "render.wireframe-toggle",
                           "time.slower",
                           "time.faster",
                           "time.reset"})
        ExpectPanelShortcut(console, router, id);
    EXPECT_EQ(effects, 6);
    std::string error;
    ASSERT_TRUE(console.Bindings().Rebind("render.shaders", KeyChord{75, 2}, error));
    ASSERT_TRUE(console.Widgets().SetVisible("render.shaders", true));
    const auto matched = console.Bindings().Match({75, 2}, 1, Gameplay);
    ASSERT_TRUE(matched.has_value());
    if (!matched.has_value())
        return;
    ASSERT_EQ(router.Key(75, 1, false, true), KeyRoute::DeveloperShortcut);
    EXPECT_TRUE(console.InvokeAction(*matched).success);
    EXPECT_FALSE(console.Widgets().Visible("render.shaders"));
    EXPECT_EQ(router.Character('k'), InputOwner::Unfocused);
}

TEST(DeveloperRouting, TextCaptureBlocksFunctionActionsTimeControlsAndReboundPanels) {
    for (const int text_owner : {0, 1, 2}) {
        UiInputRouter router;
        auto state = World();
        state.interactive_panel = text_owner != 2;
        state.console_open = text_owner == 0;
        state.imgui_text_input = text_owner != 2;
        state.rml_text_input = text_owner == 2;
        state.rml_interaction = text_owner == 2;
        router.SetOwnership(state);
        for (const int key : {294, 295, 298, 91, 93, 92, 75}) {
            EXPECT_EQ(router.Key(key, 1, false, true),
                      text_owner == 2 ? KeyRoute::RmlUi : KeyRoute::Developer);
            EXPECT_FALSE(router.GameplayAllowed());
            EXPECT_EQ(router.Character('x'),
                      text_owner == 2 ? InputOwner::RmlUi : InputOwner::Developer);
            router.Key(key, 0, false, false);
        }
    }
}

TEST(DeveloperCaptureSuppression, NormalPlayAndEveryAutomatedOverride) {
    DeveloperUiPolicy normal;
    EXPECT_TRUE(DeveloperUiAllowed(normal));
    auto no_ui = normal;
    no_ui.imgui_enabled = false;
    EXPECT_FALSE(DeveloperUiAllowed(no_ui));
    const std::vector<bool DeveloperUiPolicy::*> overrides{&DeveloperUiPolicy::scenario_active,
                                                           &DeveloperUiPolicy::timelapse,
                                                           &DeveloperUiPolicy::scene,
                                                           &DeveloperUiPolicy::frame_scan,
                                                           &DeveloperUiPolicy::render_parity,
                                                           &DeveloperUiPolicy::render_benchmark,
                                                           &DeveloperUiPolicy::survey,
                                                           &DeveloperUiPolicy::bake_impostor,
                                                           &DeveloperUiPolicy::ui_screenshot,
                                                           &DeveloperUiPolicy::ui_thumbnails};
    for (const auto flag : overrides) {
        auto capture = normal;
        capture.*flag = true;
        EXPECT_FALSE(DeveloperUiAllowed(capture));
        capture.*flag = false;
        EXPECT_TRUE(DeveloperUiAllowed(capture));
    }
}

TEST_F(ConsoleFixture, PanelLayoutFollowsVisibilityAndRejectsPassiveOrInvalidGeometry) {
    EXPECT_FALSE(console.Widgets().Layout("render.shaders"));
    ASSERT_TRUE(console.Widgets().SetVisible("render.shaders", true));
    const DeveloperPanelLayout layout{120, 80, 640, 480, true};
    ASSERT_TRUE(console.Widgets().SetLayout("render.shaders", layout));
    EXPECT_EQ(console.Widgets().Layout("render.shaders"), layout);
    const int saved = saves;
    EXPECT_TRUE(console.Widgets().SetLayout("render.shaders", layout));
    EXPECT_EQ(saves, saved);
    ASSERT_TRUE(console.Widgets().SetVisible("render.shaders", false));
    const auto closed_panel = console.Widgets().Layout("render.shaders");
    ASSERT_TRUE(closed_panel.has_value());
    if (!closed_panel.has_value())
        return;
    EXPECT_FALSE(closed_panel->open);
    EXPECT_EQ(closed_panel->width, 640);
    EXPECT_FALSE(console.Widgets().SetLayout("perf.hud", layout));
    EXPECT_FALSE(console.Widgets().SetLayout("shader.reload", layout));
    auto invalid = layout;
    invalid.width = -1;
    EXPECT_FALSE(console.Widgets().SetLayout("render.shaders", invalid));
    console.RestoreLayout(layout);
    EXPECT_TRUE(console.IsOpen());
    console.SetOpen(false);
    const auto closed_console = console.Layout();
    ASSERT_TRUE(closed_console.has_value());
    if (!closed_console.has_value())
        return;
    EXPECT_FALSE(closed_console->open);
    EXPECT_EQ(closed_console->x, 120);
}

TEST_F(ConsoleFixture, ModuleHelpIncludesDescriptionsAndResolvedActionHotkeys) {
    for (const auto& def : console.Widgets().List()) {
        const auto help = console.Submit("widgets").message;
        EXPECT_NE(help.find(def.description), std::string::npos);
        for (const auto& binding : def.BindingDefinitions())
            EXPECT_NE(
                help.find(binding.id + " = " + FormatKeyChord(console.Bindings().Get(binding.id))),
                std::string::npos);
    }
    const auto* reload = console.Widgets().Find("shader.reload");
    ASSERT_NE(reload, nullptr);
    EXPECT_EQ(reload->presentation, Presentation::ActionOnly);
    EXPECT_FALSE(reload->draw);
    EXPECT_FALSE(console.Submit("widget show shader.reload").success);
    EXPECT_TRUE(console.Submit("bind shader.reload Ctrl+F5").success);
    EXPECT_NE(console.Submit("widgets").message.find("shader.reload = Ctrl+F5"), std::string::npos);
}

TEST(DeveloperKeyScopes, MapsPlayAndCameraModesWithoutGlfw) {
    namespace KeyMode = Luminumbra::Client::KeyMode;
    struct SampleDef {
        unsigned key_modes = 0u;
    };
    static_assert(PlayerKeyScopes(0u) == 0u);
    static_assert(PlayerKeyScopes(KeyMode::Play) == static_cast<unsigned>(Gameplay));
    static_assert(PlayerKeyScopes(KeyMode::Camera) == static_cast<unsigned>(FreeCamera));
    static_assert(PlayerKeyScopes(KeyMode::PlayAndCamera) ==
                  (static_cast<unsigned>(Gameplay) | static_cast<unsigned>(FreeCamera)));
    static_assert(PlayerKeyScopes(SampleDef{KeyMode::ClimbOrFly | KeyMode::Camera}) ==
                  (static_cast<unsigned>(Gameplay) | static_cast<unsigned>(FreeCamera)));

    EXPECT_EQ(PlayerKeyScopes(0u), 0u);
    EXPECT_EQ(PlayerKeyScopes(KeyMode::PauseMenu), 0u);
    EXPECT_EQ(PlayerKeyScopes(KeyMode::PackMenu), 0u);
    EXPECT_EQ(PlayerKeyScopes(SampleDef{KeyMode::OnFoot}), static_cast<unsigned>(Gameplay));
    EXPECT_EQ(PlayerKeyScopes(SampleDef{KeyMode::Swimming}), static_cast<unsigned>(Gameplay));
    EXPECT_EQ(PlayerKeyScopes(SampleDef{KeyMode::Camera}), static_cast<unsigned>(FreeCamera));
    EXPECT_EQ(PlayerKeyScopes(SampleDef{KeyMode::Play | KeyMode::PackMenu}),
              static_cast<unsigned>(Gameplay));
    EXPECT_EQ(PlayerKeyScopes(SampleDef{KeyMode::PlayAndCamera}),
              static_cast<unsigned>(Gameplay) | static_cast<unsigned>(FreeCamera));
}
} // namespace
