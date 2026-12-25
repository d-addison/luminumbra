#include "core/StartupDisplay.h"

#include <gtest/gtest.h>

namespace {
using Luminumbra::Client::ResolveStartupDisplay;
using Luminumbra::Client::StartupDisplay;
using Luminumbra::Client::ScenarioHarness::WindowMode;

TEST(StartupDisplay, SavedModeAndSizeApplyToAPlayerWindow) {
    const auto display = ResolveStartupDisplay(
        {.interactive = true, .saved_mode = "windowed", .saved_resolution = "1920x1080"});
    if (!display) {
        FAIL() << "display is missing";
    }
    EXPECT_EQ(display->mode, WindowMode::Windowed);
    EXPECT_EQ(display->width, 1920);
    EXPECT_EQ(display->height, 1080);
    EXPECT_EQ(ResolveStartupDisplay({.interactive = true, .saved_mode = "fullscreen"})
                  .value_or(StartupDisplay{})
                  .mode,
              WindowMode::Fullscreen);
}

TEST(StartupDisplay, CommandLineWinsOverSavedSettings) {
    const auto display = ResolveStartupDisplay({.interactive = true,
                                                .command_mode = WindowMode::Borderless,
                                                .command_resolution = "1600x900",
                                                .saved_mode = "windowed",
                                                .saved_resolution = "1920x1080"});
    if (!display) {
        FAIL() << "display is missing";
    }
    EXPECT_EQ(display->mode, WindowMode::Borderless);
    EXPECT_EQ(display->width, 1600);
    EXPECT_EQ(display->height, 900);
}

TEST(StartupDisplay, MissingOrDamagedSettingsUseTheDefault) {
    for (const char* resolution : {"", "wide", "0x0", "-1x20", "1920"}) {
        const auto display = ResolveStartupDisplay(
            {.interactive = true, .saved_mode = "tablet", .saved_resolution = resolution});
        if (!display) {
            FAIL() << resolution;
        }
        EXPECT_EQ(display->mode, WindowMode::Borderless);
        EXPECT_EQ(display->width, 1280);
        EXPECT_EQ(display->height, 720);
    }
}

TEST(StartupDisplay, AutomatedRunsIgnorePlayerSettings) {
    EXPECT_FALSE(ResolveStartupDisplay(
        {.interactive = false, .saved_mode = "windowed", .saved_resolution = "3840x2160"}));
}
} // namespace
