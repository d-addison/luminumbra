#include "ui/HudLayout.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <utility>

namespace {
using namespace Luminumbra::Client::UI;

constexpr std::array<std::pair<float, float>, 5> kScreens = {
    {{1280, 720}, {1920, 1080}, {2560, 1440}, {3440, 1440}, {3840, 2160}}};

// The accepted default density for a screen; UiInputSettings owns the rule.
HudView ViewOf(std::pair<float, float> screen, float density = 1.0f) {
    return {screen.first, screen.second, density, 14.0f * density};
}

HudElement Hint() {
    return {"hint", "Hint", {1, -1, 28, 24}, {120, 48}};
}

HudElement Warning() {
    HudElement warning{"warning", "Warning", {0, 1, 0, 80}, {300, 40}};
    warning.essential = true;
    return warning;
}

void ExpectOnScreen(const HudBox& box, const HudView& view) {
    EXPECT_GE(box.x, 0.0f);
    EXPECT_GE(box.y, 0.0f);
    EXPECT_LE(box.x + box.width, view.width + 0.01f);
    EXPECT_LE(box.y + box.height, view.height + 0.01f);
}

TEST(HudLayout, RegistrationNeedsAnIdANameAPlaceAndUsableLimits) {
    HudElements elements;
    ASSERT_TRUE(elements.Register(Hint()));
    EXPECT_FALSE(elements.Register(Hint())) << "duplicate id";
    const auto refused = [&](auto change) {
        auto element = Warning();
        change(element);
        return !elements.Register(std::move(element));
    };
    EXPECT_TRUE(refused([](HudElement& e) { e.id.clear(); }));
    EXPECT_TRUE(refused([](HudElement& e) { e.id.assign(HudSettings::kIdLimit + 1, 'a'); }));
    EXPECT_TRUE(refused([](HudElement& e) { e.name.clear(); }));
    EXPECT_TRUE(refused([](HudElement& e) { e.anchor.horizontal = 2; }));
    EXPECT_TRUE(refused([](HudElement& e) { e.anchor.x = std::nanf(""); }));
    EXPECT_TRUE(refused([](HudElement& e) { e.size.width = 0; }));
    EXPECT_TRUE(refused([](HudElement& e) { e.max_scale = e.min_scale / 2; }));
    EXPECT_EQ(elements.List().size(), 1u);
    ASSERT_TRUE(elements.Register(Warning()));
    EXPECT_NE(elements.Find("warning"), nullptr);
    EXPECT_EQ(elements.Find("missing"), nullptr);
}

TEST(HudLayout, DefaultPlacesFollowEdgesAndCentreOnEveryScreen) {
    const HudSettings settings;
    for (const auto& screen : kScreens) {
        SCOPED_TRACE(screen.first);
        const auto view = ViewOf(screen, 1.25f);
        const auto hint = ResolveHud(Hint(), settings, view, Hint().size);
        EXPECT_FLOAT_EQ(hint.x, view.width - (28 + 120) * 1.25f);
        EXPECT_FLOAT_EQ(hint.y, 24 * 1.25f);
        const auto warning = ResolveHud(Warning(), settings, view, Warning().size);
        EXPECT_FLOAT_EQ(warning.x, (view.width - 300 * 1.25f) / 2);
        EXPECT_FLOAT_EQ(warning.y, view.height - (80 + 40) * 1.25f);
        EXPECT_FLOAT_EQ(warning.scale, 1.0f);
        EXPECT_FLOAT_EQ(warning.opacity, 1.0f);
        EXPECT_TRUE(warning.visible);
    }
}

TEST(HudLayout, AMoveKeepsItsEdgeAcrossScreensAndNeverLeavesThem) {
    const auto element = Hint();
    const auto view = ViewOf({3440, 1440});
    for (const auto& [x, y] : {std::pair{40.0f, 1300.0f}, {1700.0f, 700.0f}, {3300.0f, 60.0f}}) {
        HudSettings settings;
        MoveHud(element, settings, view, element.size, x, y);
        const auto moved = ResolveHud(element, settings, view, element.size);
        EXPECT_NEAR(moved.x, x, 0.01f);
        EXPECT_NEAR(moved.y, y, 0.01f);
        const auto anchor = settings.elements.at("hint").anchor;
        if (!anchor)
            FAIL() << "the hint has no anchor";
        for (const auto& screen : kScreens) {
            const auto other = ViewOf(screen);
            const auto box = ResolveHud(element, settings, other, element.size);
            ExpectOnScreen(box, other);
            if (anchor->horizontal == 1) {
                EXPECT_NEAR(other.width - box.x, view.width - moved.x, 0.01f);
            }
            if (anchor->horizontal == -1) {
                EXPECT_NEAR(box.x, moved.x, 0.01f);
            }
            EXPECT_EQ(PlacementOf(settings, "hint").anchor, anchor) << "resolving never saves";
        }
    }
    HudSettings settings;
    MoveHud(element, settings, view, element.size, -900, 90000);
    ExpectOnScreen(ResolveHud(element, settings, view, element.size), view);
    const auto before = settings;
    MoveHud(element, settings, view, element.size, std::nanf(""), 0);
    MoveHud(element, settings, HudView{}, element.size, 0, 0);
    EXPECT_EQ(settings, before);
}

TEST(HudLayout, DamagedOrFarAwayPlacesAreBroughtBack) {
    HudSettings settings;
    settings.scale = HudSettings::kMaxScale;
    settings.elements["hint"] = {HudAnchor{-1, 0, -10000, 10000}, 2.0f, 0.0f, true};
    for (const auto& screen : kScreens) {
        const auto view = ViewOf(screen);
        const auto box = ResolveHud(Hint(), settings, view, Hint().size);
        ExpectOnScreen(box, view);
        EXPECT_FLOAT_EQ(box.opacity, HudSettings::kMinOpacity);
    }
    // Larger than the screen: the top left corner stays reachable.
    const auto small = ViewOf({200, 60});
    const auto box = ResolveHud(Hint(), settings, small, Hint().size);
    EXPECT_FLOAT_EQ(box.x, 0.0f);
    EXPECT_FLOAT_EQ(box.y, 0.0f);
}

TEST(HudLayout, WholeDisplayAndElementSizesMultiply) {
    HudSettings settings;
    settings.scale = 1.5f;
    settings.elements["hint"].scale = 1.2f;
    const auto box = ResolveHud(Hint(), settings, ViewOf({1920, 1080}), Hint().size);
    EXPECT_NEAR(box.width, 120 * 1.5f * 1.2f, 0.01f);
    EXPECT_NEAR(1920 - box.x - box.width, 28 * 1.5f, 0.01f);
}

TEST(HudLayout, ShrinkingStopsAtReadableTextWithoutEnlargingSmallText) {
    HudSettings settings;
    settings.scale = HudSettings::kMinScale;
    settings.elements["hint"].scale = HudSettings::kMinScale;
    for (const float text : {8.0f, 12.0f, 13.0f, 14.0f, 20.0f, 28.0f, 60.0f}) {
        SCOPED_TRACE(text);
        HudView view{1920, 1080, text / 14.0f, text};
        const auto box = ResolveHud(Hint(), settings, view, Hint().size);
        const float drawn = text * box.display_scale * box.scale;
        EXPECT_GE(drawn, std::min(text, kMinHudTextPx) - 0.01f);
        EXPECT_LE(box.display_scale, 1.0f);
        EXPECT_LE(box.scale, 1.0f);
    }
}

TEST(HudLayout, AnElementKeepsItsOwnLimits) {
    auto element = Hint();
    element.min_scale = 0.9f;
    element.max_scale = 1.1f;
    HudSettings settings;
    const auto view = ViewOf({3840, 2160}, 2.0f);
    settings.elements["hint"].scale = 2.0f;
    EXPECT_FLOAT_EQ(ResolveHud(element, settings, view, element.size).scale, 1.1f);
    settings.elements["hint"].scale = 0.5f;
    EXPECT_FLOAT_EQ(ResolveHud(element, settings, view, element.size).scale, 0.9f);
}

TEST(HudLayout, EssentialWarningsMoveButNeverDisappear) {
    const auto warning = Warning();
    HudSettings settings;
    const auto view = ViewOf({1920, 1080});
    ShowHud(warning, settings, false);
    EXPECT_TRUE(settings.elements.empty());
    settings.elements["warning"] = {std::nullopt, 1.0f, 0.0f, false}; // Edited by hand.
    auto box = ResolveHud(warning, settings, view, warning.size);
    EXPECT_TRUE(box.visible);
    EXPECT_FLOAT_EQ(box.opacity, kMinEssentialOpacity);
    MoveHud(warning, settings, view, warning.size, 10, 20);
    box = ResolveHud(warning, settings, view, warning.size);
    EXPECT_NEAR(box.x, 10, 0.01f);
    EXPECT_NEAR(box.y, 20, 0.01f);
    HudElements elements;
    ASSERT_TRUE(elements.Register(warning));
    EXPECT_FALSE(elements.BindVisibility("warning", [] { return false; }, [](bool) {}));
}

TEST(HudLayout, ResetRestoresOneOrEverythingIncludingAnExistingSwitch) {
    bool shown = true;
    HudElements elements;
    ASSERT_TRUE(elements.Register(Hint()));
    ASSERT_TRUE(elements.Register({"perf", "Performance", {-1, -1, 10, 10}, {330, 190}}));
    ASSERT_TRUE(
        elements.BindVisibility("perf", [&] { return shown; }, [&](bool show) { shown = show; }));
    HudSettings settings;
    settings.scale = 1.4f;
    ShowHud(*elements.Find("perf"), settings, false);
    EXPECT_FALSE(shown);
    ShowHud(*elements.Find("hint"), settings, false);
    settings.elements["perf"].scale = 1.5f;
    const auto view = ViewOf({1920, 1080});
    EXPECT_FALSE(ResolveHud(*elements.Find("hint"), settings, view, {120, 48}).visible);

    ResetHud(*elements.Find("hint"), settings);
    EXPECT_TRUE(ResolveHud(*elements.Find("hint"), settings, view, {120, 48}).visible);
    EXPECT_FLOAT_EQ(settings.scale, 1.4f);
    EXPECT_FLOAT_EQ(settings.elements.at("perf").scale, 1.5f);
    EXPECT_FALSE(shown);

    ResetHud(elements, settings);
    EXPECT_EQ(settings, HudSettings{});
    EXPECT_TRUE(shown);
}

TEST(HudLayout, ThePanelMovesAwayFromTheSelectedElementAndThenStays) {
    const auto at = [](float x) {
        HudBox box;
        box.x = x;
        box.width = 300;
        return box;
    };
    EXPECT_TRUE(PanelOnRight(false, at(0), 1280, 420, 24));
    EXPECT_TRUE(PanelOnRight(true, at(0), 1280, 420, 24));
    EXPECT_FALSE(PanelOnRight(true, at(980), 1280, 420, 24));
    EXPECT_FALSE(PanelOnRight(false, at(490), 1280, 420, 24)) << "covered by neither side";
    EXPECT_TRUE(PanelOnRight(true, at(490), 1280, 420, 24)) << "covered by neither side";
}
} // namespace
