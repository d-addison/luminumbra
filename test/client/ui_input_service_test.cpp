#include "app/UiInputRouter.h"
#include "app/UiInputService.h"
#include "debug/DeveloperConsole.h"
#include "ui/core/UiActionRegistry.h"

#include <gtest/gtest.h>

#include <array>
#include <limits>

namespace Luminumbra::Client::App {
namespace {
constexpr InputContextPolicy kGameplay{InputOwner::Gameplay, CursorMode::Captured, false};
constexpr InputContextPolicy kMenu{InputOwner::RmlUi, CursorMode::Visible, false};
constexpr InputContextPolicy kText{InputOwner::Developer, CursorMode::Visible, true};

TEST(UiInputService, EngineActionsComposeWithInputWithoutGameRegistration) {
    UiInputService input;
    UI::UiActionRegistry actions;
    constexpr UI::ActionKey<UI::ButtonCallback> open{"tools.open"};
    constexpr UI::ActionKey<std::function<int()>> wrong{"tools.open"};
    constexpr UI::ActionKey<std::function<int()>> count{"tools.count"};
    const UI::ButtonEvent event{"panel", "search", "filter"};
    EXPECT_FALSE(actions.Dispatch(open, event));
    EXPECT_FALSE(actions.Register(open, {}));
    {
        ScopedInputContext panel(input, {InputOwner::Developer, CursorMode::Visible, false});
        ScopedInputContext text(input, {InputOwner::RmlUi, CursorMode::Visible, true});
        ASSERT_TRUE(input.Focus(panel.Id()));
        input.KeyDown(65);
        ASSERT_TRUE(actions.Register(open, [&](const UI::ButtonEvent& click) {
            EXPECT_EQ(click.value, "filter");
            EXPECT_TRUE(input.Focus(text.Id()));
            EXPECT_TRUE(actions.Remove(open));
        }));
        EXPECT_FALSE(actions.Register(open, [](const UI::ButtonEvent&) {}));
        EXPECT_FALSE(actions.Set(wrong, [] { return 42; }));
        EXPECT_FALSE(actions.Find(wrong));
        EXPECT_FALSE(actions.Remove(wrong));
        ASSERT_TRUE(actions.Dispatch(open, event));
        EXPECT_TRUE(input.TextEntry());
        EXPECT_TRUE(input.KeyQuarantined(65));
        EXPECT_FALSE(input.GameplayKeyAllowed(65));
        EXPECT_FALSE(actions.Dispatch(open, event));
        ASSERT_TRUE(input.Back());
        EXPECT_EQ(input.Focused(), panel.Id());
        EXPECT_FALSE(input.TextEntry());
        ASSERT_TRUE(actions.Register(count, [calls = 0]() mutable { return ++calls; }));
        const auto first = actions.Find(count);
        ASSERT_TRUE(first);
        EXPECT_EQ(first(), 1);
        const auto second = actions.Find(count);
        ASSERT_TRUE(second);
        EXPECT_EQ(second(), 2);
        ASSERT_TRUE(actions.Set(count, [] { return 7; }));
        const auto read = actions.Find(count);
        ASSERT_TRUE(read);
        EXPECT_EQ(read(), 7);
        actions.Clear();
        EXPECT_FALSE(actions.Find(count));
    }
    EXPECT_EQ(input.RegisteredCount(), 0u);
    EXPECT_EQ(input.Owner(), InputOwner::Unfocused);
}

TEST(UiInputService, EmptyAndUnknownContextsRefuseWithoutChangingState) {
    UiInputService service;
    const InputContextId unknown{42};
    EXPECT_EQ(service.Focused(), InputContextId{});
    EXPECT_EQ(service.Owner(), InputOwner::Unfocused);
    EXPECT_EQ(service.Cursor(), CursorMode::Visible);
    EXPECT_FALSE(service.TextEntry());
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    EXPECT_FALSE(service.Back());
    for (const auto id : {InputContextId{}, unknown}) {
        EXPECT_FALSE(service.Focus(id));
        EXPECT_FALSE(service.Unfocus(id));
        EXPECT_FALSE(service.Update(id, kText));
        EXPECT_FALSE(service.Unregister(id));
    }
    EXPECT_EQ(service.RegisteredCount(), 0u);
    EXPECT_EQ(service.Revision(), 0u);
    EXPECT_TRUE(service.TakeReleasedKeys().none());
}

TEST(UiInputService, CapacityRefusalAndStaleIdsLeaveFocusAndPolicyUnchanged) {
    UiInputService service;
    std::array<InputContextId, UiInputService::kMaxContexts> ids{};
    for (auto& id : ids) {
        id = service.Register(kGameplay);
        ASSERT_NE(id, InputContextId{});
        ASSERT_TRUE(service.Focus(id));
    }
    const auto revision = service.Revision();
    EXPECT_EQ(service.Register(kText), InputContextId{});
    EXPECT_EQ(service.RegisteredCount(), ids.size());
    EXPECT_EQ(service.Focused(), ids.back());
    EXPECT_EQ(service.Owner(), InputOwner::Gameplay);
    EXPECT_EQ(service.Revision(), revision);
    const auto stale = ids.front();
    ASSERT_TRUE(service.Unregister(stale));
    const auto replacement = service.Register(kText);
    ASSERT_NE(replacement, InputContextId{});
    EXPECT_NE(replacement, stale);
    EXPECT_FALSE(service.Focus(stale));
    EXPECT_FALSE(service.Update(stale, kText));
    EXPECT_FALSE(service.Unregister(stale));
    EXPECT_EQ(service.Revision(), revision);
    EXPECT_TRUE(service.Focus(replacement));
    EXPECT_EQ(service.Owner(), InputOwner::Developer);
    EXPECT_TRUE(service.Back());
    EXPECT_EQ(service.Focused(), ids.back());
    {
        ScopedInputContext refused(service, kMenu);
        EXPECT_EQ(refused.Id(), InputContextId{});
    }
    EXPECT_EQ(service.RegisteredCount(), ids.size());
}

TEST(UiInputService, BackRestoresOriginAndRepeatedFocusNeverDuplicatesEntries) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ScopedInputContext menu(service, kMenu);
    ScopedInputContext text(service, kText);
    ASSERT_TRUE(service.Focus(root.Id()));
    ASSERT_TRUE(service.Focus(menu.Id()));
    ASSERT_TRUE(service.Focus(text.Id()));
    const auto revision = service.Revision();
    EXPECT_TRUE(service.Focus(text.Id()));
    EXPECT_EQ(service.Revision(), revision);
    ASSERT_TRUE(service.Back());
    EXPECT_EQ(service.Focused(), menu.Id());
    EXPECT_EQ(service.Cursor(), CursorMode::Visible);
    ASSERT_TRUE(service.Back());
    EXPECT_EQ(service.Focused(), root.Id());
    EXPECT_EQ(service.Cursor(), CursorMode::Captured);
    EXPECT_FALSE(service.Back());
    ASSERT_TRUE(service.Focus(menu.Id()));
    ASSERT_TRUE(service.Focus(text.Id()));
    ASSERT_TRUE(service.Focus(menu.Id()));
    ASSERT_TRUE(service.Back());
    EXPECT_EQ(service.Focused(), text.Id());
    ASSERT_TRUE(service.Back());
    EXPECT_EQ(service.Focused(), root.Id());
    EXPECT_FALSE(service.Back());
}

TEST(UiInputService, ScopedTeardownRemovesFocusedCoveredAndInactiveRegistrations) {
    UiInputService service;
    {
        ScopedInputContext root(service, kGameplay);
        ASSERT_TRUE(service.Focus(root.Id()));
        InputContextId covered;
        {
            ScopedInputContext menu(service, kMenu);
            covered = menu.Id();
            ASSERT_TRUE(service.Focus(covered));
            const auto top = service.Register(kText);
            ASSERT_TRUE(service.Focus(top));
        }
        EXPECT_EQ(service.RegisteredCount(), 2u);
        EXPECT_FALSE(service.Focus(covered));
        ASSERT_TRUE(service.Back());
        EXPECT_EQ(service.Focused(), root.Id());
        {
            ScopedInputContext focused(service, kMenu);
            ASSERT_TRUE(service.Focus(focused.Id()));
        }
        EXPECT_EQ(service.Focused(), root.Id());
        {
            ScopedInputContext inactive(service, kText);
            EXPECT_FALSE(service.Unfocus(inactive.Id()));
        }
    }
    EXPECT_EQ(service.RegisteredCount(), 1u);
    EXPECT_EQ(service.Focused(), InputContextId{});
    EXPECT_EQ(service.Owner(), InputOwner::Unfocused);
    EXPECT_EQ(service.Cursor(), CursorMode::Visible);
}

TEST(UiInputService, UnfocusRemovesCoveredEntriesAndCanReleaseTheRoot) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ScopedInputContext menu(service, kMenu);
    ScopedInputContext text(service, kText);
    ASSERT_TRUE(service.Focus(root.Id()));
    ASSERT_TRUE(service.Focus(menu.Id()));
    ASSERT_TRUE(service.Focus(text.Id()));
    const auto revision = service.Revision();
    ASSERT_TRUE(service.Unfocus(menu.Id()));
    EXPECT_EQ(service.Revision(), revision);
    EXPECT_FALSE(service.Unfocus(menu.Id()));
    ASSERT_TRUE(service.Unfocus(text.Id()));
    EXPECT_EQ(service.Focused(), root.Id());
    ASSERT_TRUE(service.Unfocus(root.Id()));
    EXPECT_EQ(service.Owner(), InputOwner::Unfocused);
    EXPECT_TRUE(service.Focus(root.Id()));
    EXPECT_EQ(service.Owner(), InputOwner::Gameplay);
}

TEST(UiInputService, CaptureChangeReleasesHeldKeysUntilPhysicalRelease) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ScopedInputContext overlay(service, kGameplay);
    ASSERT_TRUE(service.Focus(root.Id()));
    service.KeyDown(0);
    service.KeyDown(87);
    service.KeyDown(511);
    ASSERT_TRUE(service.GameplayKeyAllowed(87));
    ASSERT_TRUE(service.Focus(overlay.Id()));
    auto released = service.TakeReleasedKeys();
    EXPECT_EQ(released.count(), 3u);
    EXPECT_TRUE(released.test(0));
    EXPECT_TRUE(released.test(87));
    EXPECT_TRUE(released.test(511));
    EXPECT_TRUE(service.TakeReleasedKeys().none());
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    ASSERT_TRUE(service.Back());
    service.KeyDown(87);
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    service.KeyUp(87);
    EXPECT_TRUE(service.GameplayKeyAllowed(87));
    service.KeyDown(87);
    EXPECT_TRUE(service.GameplayKeyAllowed(87));
    service.KeyUp(0);
    service.KeyUp(511);
    service.KeyUp(87);
    service.TakeReleasedKeys();
    service.ReleaseHeldInput();
    EXPECT_TRUE(service.TakeReleasedKeys().none());
    EXPECT_TRUE(service.GameplayKeyAllowed(0));
    EXPECT_TRUE(service.GameplayKeyAllowed(511));
}

TEST(UiInputService, InvalidKeyCodesCannotAllocateOrEnableGameplay) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ASSERT_TRUE(service.Focus(root.Id()));
    for (const int key :
         {-1, 512, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()}) {
        service.KeyDown(key);
        EXPECT_TRUE(service.KeyQuarantined(key));
        EXPECT_FALSE(service.GameplayKeyAllowed(key));
        service.KeyUp(key);
    }
    service.ReleaseHeldInput();
    EXPECT_TRUE(service.TakeReleasedKeys().none());
}

TEST(UiInputService, PolicyChangesOnlyReleaseTheActiveContextAndPendingReleasesSurviveKeyUp) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ScopedInputContext menu(service, kMenu);
    ASSERT_TRUE(service.Focus(root.Id()));
    service.KeyDown(87);
    const auto revision = service.Revision();
    EXPECT_TRUE(service.Update(root.Id(), kGameplay));
    EXPECT_TRUE(service.Update(menu.Id(), kText));
    EXPECT_EQ(service.Revision(), revision);
    EXPECT_TRUE(service.GameplayKeyAllowed(87));
    ASSERT_TRUE(service.Update(root.Id(), kText));
    EXPECT_GT(service.Revision(), revision);
    EXPECT_EQ(service.Owner(), InputOwner::Developer);
    EXPECT_TRUE(service.TextEntry());
    EXPECT_EQ(service.Cursor(), CursorMode::Visible);
    service.KeyUp(87);
    EXPECT_TRUE(service.TakeReleasedKeys().test(87));
    ASSERT_TRUE(service.Update(root.Id(), kGameplay));
    EXPECT_TRUE(service.GameplayKeyAllowed(87));
    ASSERT_TRUE(service.Update(root.Id(), {InputOwner::Gameplay, CursorMode::Visible, true}));
    EXPECT_EQ(service.Owner(), InputOwner::Developer);
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
}

TEST(UiInputService, WindowFocusLossPreservesNavigationAndRequiresKeyReleaseAfterReturn) {
    UiInputService service;
    ScopedInputContext root(service, kGameplay);
    ASSERT_TRUE(service.Focus(root.Id()));
    service.KeyDown(87);
    service.SetWindowFocused(false);
    EXPECT_EQ(service.Owner(), InputOwner::Unfocused);
    EXPECT_EQ(service.Cursor(), CursorMode::Visible);
    EXPECT_FALSE(service.TextEntry());
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    EXPECT_TRUE(service.TakeReleasedKeys().test(87));
    const auto revision = service.Revision();
    service.SetWindowFocused(false);
    EXPECT_EQ(service.Revision(), revision);
    service.KeyDown(65);
    service.SetWindowFocused(true);
    EXPECT_EQ(service.Focused(), root.Id());
    EXPECT_EQ(service.Cursor(), CursorMode::Captured);
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    EXPECT_FALSE(service.GameplayKeyAllowed(65));
    service.KeyUp(87);
    service.KeyUp(65);
    EXPECT_TRUE(service.GameplayKeyAllowed(87));
    EXPECT_TRUE(service.GameplayKeyAllowed(65));
}

TEST(UiInputService, FocusedTeardownReleasesKeysAndDrainsAllRegistrations) {
    UiInputService service;
    {
        ScopedInputContext root(service, kGameplay);
        ASSERT_TRUE(service.Focus(root.Id()));
        {
            ScopedInputContext text(service, kText);
            ASSERT_TRUE(service.Focus(text.Id()));
            service.KeyDown(65);
        }
        EXPECT_EQ(service.Focused(), root.Id());
        EXPECT_TRUE(service.TakeReleasedKeys().test(65));
        EXPECT_FALSE(service.GameplayKeyAllowed(65));
    }
    EXPECT_EQ(service.RegisteredCount(), 0u);
    EXPECT_EQ(service.Owner(), InputOwner::Unfocused);
}

TEST(UiInputService, EffectiveSettingsClampUserValuesAndKeepMonitorAndLayoutScalesDistinct) {
    UiInputService service;
    service.SetSettings({0.2f, true, 1.25f, 1.1f, 2.0f, 2.0f});
    const auto& settings = service.Settings();
    EXPECT_FLOAT_EQ(settings.sensitivity, 0.2f);
    EXPECT_TRUE(settings.invert_y);
    EXPECT_FLOAT_EQ(settings.dpi_x, 2.0f);
    EXPECT_FLOAT_EQ(settings.Density(2080, 1440), 1.25f * 4.0f / 3.0f);
    EXPECT_FLOAT_EQ(settings.Density(3440, 720), 1.25f);
    EXPECT_FLOAT_EQ(settings.FontScale(), 1.375f);
    service.SetSettings({std::numeric_limits<float>::quiet_NaN(), false, 9, 10, -1, 0});
    EXPECT_FLOAT_EQ(settings.sensitivity, 0.025f);
    EXPECT_FLOAT_EQ(settings.ui_scale, 2.5f);
    EXPECT_FLOAT_EQ(settings.text_scale, 1.5f);
    EXPECT_FLOAT_EQ(settings.FontScale(), 2.5f);
    EXPECT_FLOAT_EQ(settings.dpi_y, 1.0f);
    EXPECT_FLOAT_EQ(settings.dpi_x, 1.0f);
}

TEST(UiInputService, LargeScreensDoNotEnlargeTheInterfaceInProportion) {
    const Luminumbra::Client::Input::UiInputSettings settings;
    EXPECT_FLOAT_EQ(settings.Density(800, 600), 0.875f);
    EXPECT_FLOAT_EQ(settings.Density(1280, 720), 1.0f);
    EXPECT_FLOAT_EQ(settings.Density(1920, 1080), 1.0f);
    EXPECT_FLOAT_EQ(settings.Density(2560, 1440), 4.0f / 3.0f);
    EXPECT_FLOAT_EQ(settings.Density(3440, 1440), settings.Density(2560, 1440));
    EXPECT_FLOAT_EQ(settings.Density(3840, 2160), 2.0f);
}

TEST(UiInputIntegration, CallbackMatrix) {
    using enum InputOwner;
    struct Row {
        const char* name;
        UiInputOwnership state;
        KeyRoute key;
        InputOwner character;
        InputOwner pointer;
        InputOwner navigation;
        bool captured;
    };
    // Keep the callback table in docs/ui-input-services.md in sync.
    constexpr auto rows = std::to_array<Row>({
        {"Gameplay", {.in_world = true}, KeyRoute::Gameplay, Unfocused, Gameplay, Gameplay, true},
        {"Text entry",
         {.in_world = true, .rml_text_input = true},
         KeyRoute::RmlUi,
         RmlUi,
         RmlUi,
         RmlUi,
         false},
        {"Menu", {}, KeyRoute::RmlUi, RmlUi, RmlUi, RmlUi, false},
        {"Pause",
         {.in_world = true, .modal_menu = true},
         KeyRoute::RmlUi,
         RmlUi,
         RmlUi,
         RmlUi,
         false},
        {"Console",
         {.in_world = true, .console_open = true},
         KeyRoute::Developer,
         Developer,
         Developer,
         Developer,
         false},
        {"ImGui text",
         {.in_world = true, .imgui_text_input = true},
         KeyRoute::Developer,
         Developer,
         Developer,
         Developer,
         false},
        {"Tools",
         {.in_world = true, .interactive_panel = true},
         KeyRoute::Developer,
         Developer,
         Developer,
         Developer,
         false},
        {"Free camera",
         {.in_world = true, .free_camera = true},
         KeyRoute::FreeCamera,
         Unfocused,
         FreeCamera,
         FreeCamera,
         true},
        {"Unfocused",
         {.in_world = true, .window_focused = false},
         KeyRoute::Ignore,
         Unfocused,
         Unfocused,
         Unfocused,
         false},
    });
    for (const auto& row : rows) {
        SCOPED_TRACE(row.name);
        UiInputRouter router;
        router.SetOwnership(row.state);
        EXPECT_EQ(router.Key(87, 1, false, false), row.key);
        EXPECT_EQ(router.Character('w'), row.character);
        EXPECT_EQ(router.MouseButton(0, true), row.pointer);
        EXPECT_EQ(router.PointerOwner(), row.pointer);
        EXPECT_EQ(router.NavigationOwner(), row.navigation);
        EXPECT_EQ(router.CursorCaptured(), row.captured);
        EXPECT_EQ(router.GameplayAllowed(), row.key == KeyRoute::Gameplay);
        EXPECT_EQ(router.GameplayKeyAllowed(87), row.key == KeyRoute::Gameplay);
        EXPECT_EQ(router.GameplayMouseAllowed(), row.pointer == Gameplay);
    }
}

TEST(UiInputIntegration, EngineOnlyPanelWorksWithoutAnyGameRegistration) {
    UiInputService engine;
    {
        ScopedInputContext panel(engine, kText);
        ASSERT_TRUE(engine.Focus(panel.Id()));
        EXPECT_TRUE(engine.TextEntry());
        EXPECT_EQ(engine.Owner(), InputOwner::Developer);
        EXPECT_FALSE(engine.GameplayKeyAllowed(87));
        EXPECT_EQ(engine.Cursor(), CursorMode::Visible);
        EXPECT_FALSE(engine.Back());
    }
    EXPECT_EQ(engine.RegisteredCount(), 0u);
    EXPECT_EQ(engine.Owner(), InputOwner::Unfocused);

    UiInputRouter router;
    router.SetOwnership({.console_open = true});
    EXPECT_EQ(router.NavigationOwner(), InputOwner::Developer);
    EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::DeveloperEscape);
    router.SetOwnership({});
    EXPECT_FALSE(router.GameplayAllowed());
}

TEST(UiInputIntegration, BackFromPauseRestoresTheCoveredPolicy) {
    UiInputRouter router;
    router.SetOwnership({.in_world = true});
    const auto origin = router.Contexts().Focused();
    router.SetOwnership({.in_world = true, .modal_menu = true});
    ASSERT_TRUE(router.Contexts().Back());
    EXPECT_EQ(router.Contexts().Focused(), origin);
    EXPECT_TRUE(router.GameplayAllowed());
    EXPECT_TRUE(router.CursorCaptured());
}

TEST(UiInputIntegration, LoadingControlsYieldToTextAndOverlays) {
    UiInputRouter router;
    EXPECT_TRUE(router.LegacyScreenFocused());
    // The loading screen's own cancel button is an ImGui control.
    router.SetOwnership({.imgui_mouse = true});
    EXPECT_TRUE(router.LegacyScreenFocused());
    router.SetOwnership({.console_open = true, .imgui_mouse = true});
    EXPECT_FALSE(router.LegacyScreenFocused());
    router.SetOwnership({.interactive_panel = true});
    EXPECT_FALSE(router.LegacyScreenFocused());
    router.SetOwnership({.rml_text_input = true});
    EXPECT_FALSE(router.LegacyScreenFocused());
    router.SetOwnership({});
    ScopedInputContext overlay(router.Contexts(), kMenu);
    ASSERT_TRUE(router.Contexts().Focus(overlay.Id()));
    EXPECT_FALSE(router.LegacyScreenFocused());
}

TEST(UiInputIntegration, HeldToggleCannotOpenAnotherLayerUntilReleased) {
    UiInputRouter router;
    router.SetOwnership({.in_world = true});
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::ConsoleToggle);
    router.SetOwnership({.in_world = true, .console_open = true});
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::Ignore);
    router.Key(290, 0, false, false);
    EXPECT_EQ(router.Key(290, 1, true, true), KeyRoute::ConsoleToggle);
}

TEST(UiInputIntegration, HeldButtonsAndKeysRequireNeutralAfterEveryInterruption) {
    for (const int interruption : {0, 1, 2}) {
        UiInputRouter router;
        UiInputOwnership world{.in_world = true};
        router.SetOwnership(world);
        auto& service = router.Contexts();
        ASSERT_EQ(router.Key(87, 1, false, false), KeyRoute::Gameplay);
        ASSERT_EQ(router.MouseButton(0, true), InputOwner::Gameplay);
        if (interruption == 0)
            router.SetOwnership({.in_world = true, .modal_menu = true});
        else if (interruption == 1)
            router.SetOwnership({.in_world = true, .window_focused = false});
        else
            service.ReleaseHeldInput();
        EXPECT_TRUE(service.TakeReleasedKeys().test(87));
        EXPECT_TRUE(service.TakeReleasedButtons().test(0));
        router.SetOwnership(world);
        EXPECT_TRUE(service.TakeReleasedButtons().none());
        EXPECT_TRUE(service.TakeReleasedKeys().none());
        EXPECT_EQ(router.MouseButton(0, true), InputOwner::Unfocused);
        EXPECT_FALSE(router.GameplayKeyAllowed(87));
        router.Key(87, 0, false, false);
        router.MouseButton(0, false);
        EXPECT_EQ(router.MouseButton(0, true), InputOwner::Gameplay);
        EXPECT_TRUE(router.GameplayKeyAllowed(87));
        EXPECT_EQ(router.MouseButton(-1, true), InputOwner::Unfocused);
        EXPECT_EQ(router.MouseButton(999, true), InputOwner::Unfocused);
    }
}

TEST(UiInputIntegration, WindowShortcutsDoNotBypassTextOrReachGameplayPolls) {
    UiInputRouter router;
    router.SetOwnership({.in_world = true, .rml_text_input = true});
    EXPECT_EQ(router.Key(300, 1, false, false, true), KeyRoute::RmlUi);
    router.Key(300, 0, false, false);
    router.SetOwnership({.in_world = true});
    EXPECT_EQ(router.Key(300, 1, false, false, true), KeyRoute::WindowShortcut);
    EXPECT_FALSE(router.GameplayKeyAllowed(300));
    EXPECT_EQ(router.Key(300, 2, false, false), KeyRoute::Ignore);
    router.Key(300, 0, false, false);
    EXPECT_TRUE(router.GameplayKeyAllowed(300));
}

TEST(UiInputIntegration, ShortcutAndBindingPressCannotAlsoDrivePolledGameplay) {
    UiInputRouter router;
    UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    for (const bool toggle : {false, true}) {
        ASSERT_EQ(router.Key(87, 1, toggle, true),
                  toggle ? KeyRoute::ConsoleToggle : KeyRoute::DeveloperShortcut);
        EXPECT_FALSE(router.GameplayKeyAllowed(87));
        EXPECT_TRUE(router.GameplayKeyAllowed(65));
        EXPECT_EQ(router.Key(87, 2, false, false), KeyRoute::Ignore);
        router.Key(87, 0, false, false);
        EXPECT_TRUE(router.GameplayKeyAllowed(87));
    }
    world.binding_capture = true;
    router.SetOwnership(world);
    EXPECT_EQ(router.Key(87, 1, false, false), KeyRoute::Capture);
    world.binding_capture = false;
    router.SetOwnership(world);
    EXPECT_FALSE(router.GameplayKeyAllowed(87));
}

TEST(UiInputService, OnePhysicalHoldProducesOnlyOneReleaseAcrossNestedFocusChanges) {
    UiInputService service;
    ScopedInputContext play(service, kGameplay);
    ScopedInputContext menu(service, kMenu);
    service.Focus(play.Id());
    service.KeyDown(87);
    service.Focus(menu.Id());
    EXPECT_TRUE(service.TakeReleasedKeys().test(87));
    service.SetWindowFocused(false);
    service.SetWindowFocused(true);
    ASSERT_TRUE(service.Back());
    EXPECT_TRUE(service.TakeReleasedKeys().none());
    EXPECT_FALSE(service.GameplayKeyAllowed(87));
    service.KeyUp(87);
    service.KeyDown(87);
    service.ReleaseHeldInput();
    EXPECT_TRUE(service.TakeReleasedKeys().test(87));
}

TEST(UiInputIntegration, RegisteredMenuMasksWorldBindingsAndHeldRepeats) {
    UiInputRouter router;
    UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    ASSERT_EQ(router.Key(87, 1, false, false), KeyRoute::Gameplay);
    ScopedInputContext menu(router.Contexts(), kMenu);
    ASSERT_TRUE(router.Contexts().Focus(menu.Id()));
    EXPECT_FALSE(router.WorldShortcutsAllowed());
    EXPECT_EQ(router.Key(87, 2, false, false), KeyRoute::Ignore);
    EXPECT_EQ(router.Character('w'), InputOwner::Unfocused);
    router.Key(87, 0, false, false);
    EXPECT_EQ(router.Key(87, 1, false, false), KeyRoute::RmlUi);
    EXPECT_EQ(router.Character('w'), InputOwner::RmlUi);
}

TEST(UiInputIntegration, RegisteredTextEntryBlocksGameplayAndDeveloperShortcuts) {
    for (const auto owner : {InputOwner::Developer, InputOwner::RmlUi}) {
        UiInputRouter router;
        EXPECT_FALSE(router.SetOwnership({}));
        UiInputOwnership world;
        world.in_world = true;
        router.SetOwnership(world);
        ScopedInputContext entry(router.Contexts(), {owner, CursorMode::Visible, true});
        ASSERT_TRUE(router.Contexts().Focus(entry.Id()));
        EXPECT_TRUE(router.SetOwnership(world));
        EXPECT_FALSE(router.SetOwnership(world));
        EXPECT_FALSE(router.GameplayAllowed());
        EXPECT_FALSE(router.GameplayMouseAllowed());
        EXPECT_FALSE(router.CursorCaptured());
        EXPECT_FALSE(router.GameplayKeyAllowed(87));
        EXPECT_EQ(router.Key(87, 1, false, true),
                  owner == InputOwner::RmlUi ? KeyRoute::RmlUi : KeyRoute::Developer);
        EXPECT_EQ(router.Key(294, 1, false, true),
                  owner == InputOwner::RmlUi ? KeyRoute::RmlUi : KeyRoute::Developer);
        EXPECT_EQ(router.Character('w'), owner);
        EXPECT_TRUE(router.Contexts().Back());
        EXPECT_TRUE(router.SetOwnership(world));
        EXPECT_TRUE(router.GameplayAllowed());
        EXPECT_FALSE(router.GameplayKeyAllowed(87));
        EXPECT_EQ(router.Key(87, 2, false, false), KeyRoute::Ignore);
        router.Key(87, 0, false, false);
        EXPECT_EQ(router.Key(87, 1, false, false), KeyRoute::Gameplay);
    }
}

TEST(UiInputIntegration, ConsoleBackRestoresOriginAndReopeningKeepsRegistrationBounded) {
    Debug::DeveloperConsole console;
    console.Initialize({});
    UiInputRouter router;
    UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    ScopedInputContext origin(router.Contexts(), kMenu);
    ASSERT_TRUE(router.Contexts().Focus(origin.Id()));
    for (int iteration = 0; iteration < 3; ++iteration) {
        console.SetOpen(true);
        world.console_open = console.IsOpen();
        ASSERT_TRUE(router.SetOwnership(world));
        EXPECT_EQ(router.Owner(), InputOwner::Developer);
        EXPECT_NE(router.Contexts().Focused(), origin.Id());
        EXPECT_EQ(router.Key(256, 1, false, false), KeyRoute::DeveloperEscape);
        router.Key(256, 0, false, false);
        ASSERT_TRUE(console.CloseTopInteraction());
        world.console_open = console.IsOpen();
        ASSERT_TRUE(router.SetOwnership(world));
        EXPECT_EQ(router.Contexts().Focused(), origin.Id());
        EXPECT_EQ(router.Owner(), InputOwner::RmlUi);
        EXPECT_FALSE(router.CursorCaptured());
        EXPECT_EQ(router.Contexts().RegisteredCount(), 3u);
    }
    ASSERT_TRUE(router.Contexts().Back());
    router.SetOwnership(world);
    EXPECT_EQ(router.Owner(), InputOwner::Gameplay);
    EXPECT_TRUE(router.CursorCaptured());
    console.Shutdown();
}

TEST(UiInputIntegration, ConsoleRegistrationRemainsAvailableAtCapacity) {
    UiInputRouter router;
    UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    for (std::size_t index = 2; index < UiInputService::kMaxContexts; ++index) {
        ASSERT_NE(router.Contexts().Register(kMenu), InputContextId{});
    }
    EXPECT_EQ(router.Contexts().Register(kMenu), InputContextId{});
    world.console_open = true;
    ASSERT_TRUE(router.SetOwnership(world));
    EXPECT_EQ(router.Owner(), InputOwner::Developer);
    EXPECT_FALSE(router.CursorCaptured());
    world.console_open = false;
    ASSERT_TRUE(router.SetOwnership(world));
    EXPECT_EQ(router.Owner(), InputOwner::Gameplay);
    EXPECT_TRUE(router.CursorCaptured());
}
} // namespace
} // namespace Luminumbra::Client::App
