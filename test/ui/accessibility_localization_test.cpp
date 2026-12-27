#include "ui/AccessibilityModel.h"
#include "ui/Localization.h"

#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using Luminumbra::Client::UI::AccessibilitySettings;
using Luminumbra::Client::UI::BuildAccessibleTheme;
using Luminumbra::Client::UI::ClampCameraShakeScale;
using Luminumbra::Client::UI::ClampSubtitleScale;
using Luminumbra::Client::UI::ClampTextScale;
using Luminumbra::Client::UI::ClampUiScale;
using Luminumbra::Client::UI::ColorDistanceSrgb;
using Luminumbra::Client::UI::ColorVisionPalette;
using Luminumbra::Client::UI::ColorVisionPaletteId;
using Luminumbra::Client::UI::ContrastRatio;
using Luminumbra::Client::UI::CueCategory;
using Luminumbra::Client::UI::FormatLocalizedTemplate;
using Luminumbra::Client::UI::FormatSubtitleCue;
using Luminumbra::Client::UI::GeneratePseudoLocale;
using Luminumbra::Client::UI::LocaleCatalog;
using Luminumbra::Client::UI::LocalizationCatalogSet;
using Luminumbra::Client::UI::ParseColorVisionPalette;
using Luminumbra::Client::UI::ParseHexColor;
using Luminumbra::Client::UI::RebindAction;
using Luminumbra::Client::UI::RgbColor;
using Luminumbra::Client::UI::SimulateColorVision;
using Luminumbra::Client::UI::SubtitleCue;
using Luminumbra::Client::UI::SubtitleQueue;
using Luminumbra::Client::UI::Theme;
using Luminumbra::Client::UI::Utf8CodepointCount;
using Luminumbra::Client::UI::ValidateLocaleKey;
using Luminumbra::Client::UI::ValidateLocaleTag;
using Luminumbra::Client::UI::VerifyRebindableControls;
using Luminumbra::Client::UI::VerifyThemeContrast;

std::filesystem::path ShippedBaseLocalePath() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "locales" / "en-US.json";
}

TEST(LocalizationTest, LoadsShippedBaseLocaleCatalog) {
    LocaleCatalog catalog;
    std::string error;
    ASSERT_TRUE(LocaleCatalog::LoadFromFile(ShippedBaseLocalePath(), catalog, error)) << error;
    EXPECT_EQ(catalog.locale, "en-US");
    EXPECT_EQ(catalog.direction, "ltr");
    EXPECT_FALSE(catalog.display_name.empty());
    EXPECT_GE(catalog.strings.size(), 40u);
    EXPECT_TRUE(catalog.strings.contains("menu.new_world"));
    EXPECT_TRUE(catalog.strings.contains("controls.free_camera"));
    EXPECT_TRUE(catalog.strings.contains("accessibility.color_palette"));
}

TEST(LocalizationTest, RejectsInvalidCatalogStructures) {
    LocaleCatalog catalog;
    std::string error;

    const std::string unsorted_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English",
        "direction": "ltr",
        "strings": {
            "zeta.key": "Last",
            "alpha.key": "First"
        }
    })";
    EXPECT_FALSE(LocaleCatalog::LoadFromJsonString(unsorted_json, catalog, error));
    EXPECT_NE(error.find("sorted"), std::string::npos);

    const std::string duplicate_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English",
        "direction": "ltr",
        "strings": {
            "alpha.key": "First",
            "alpha.key": "Second"
        }
    })";
    EXPECT_FALSE(LocaleCatalog::LoadFromJsonString(duplicate_json, catalog, error));
    EXPECT_NE(error.find("duplicate"), std::string::npos);

    const std::string bad_placeholder_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English",
        "direction": "ltr",
        "strings": {
            "hud.count": "{count / 5"
        }
    })";
    EXPECT_FALSE(LocaleCatalog::LoadFromJsonString(bad_placeholder_json, catalog, error));
    EXPECT_NE(error.find("unclosed"), std::string::npos);

    const std::string empty_value_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English",
        "direction": "ltr",
        "strings": {
            "alpha.key": ""
        }
    })";
    EXPECT_FALSE(LocaleCatalog::LoadFromJsonString(empty_value_json, catalog, error));

    EXPECT_FALSE(ValidateLocaleKey("Bad.Key"));
    EXPECT_FALSE(ValidateLocaleKey("trailing."));
    EXPECT_TRUE(ValidateLocaleKey("controls.free_camera"));
    EXPECT_FALSE(ValidateLocaleTag("english"));
    EXPECT_TRUE(ValidateLocaleTag("en-US"));
    EXPECT_TRUE(ValidateLocaleTag("qps-ploc"));
}

TEST(LocalizationTest, ResolvesWithFallbackToBaseLocaleAndKeyName) {
    LocaleCatalog base;
    std::string error;
    const std::string base_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English",
        "direction": "ltr",
        "strings": {
            "common.apply": "Apply",
            "common.cancel": "Cancel",
            "hud.progress": "{count} / {total}"
        }
    })";
    ASSERT_TRUE(LocaleCatalog::LoadFromJsonString(base_json, base, error)) << error;

    LocaleCatalog active;
    const std::string active_json = R"({
        "schema": "luminumbra.locale.v1",
        "locale": "fr-FR",
        "display_name": "Francais",
        "direction": "ltr",
        "fallback": "en-US",
        "strings": {
            "common.apply": "Appliquer"
        }
    })";
    ASSERT_TRUE(LocaleCatalog::LoadFromJsonString(active_json, active, error)) << error;

    LocalizationCatalogSet catalog_set;
    catalog_set.SetBase(base);
    catalog_set.SetActive(active);

    EXPECT_EQ(catalog_set.ActiveLocaleTag(), "fr-FR");
    EXPECT_EQ(catalog_set.Resolve("common.apply"), "Appliquer");
    EXPECT_EQ(catalog_set.Resolve("common.cancel"), "Cancel");
    EXPECT_EQ(catalog_set.Resolve("missing.key"), "missing.key");

    const std::vector<std::string> missing = catalog_set.MissingKeysInActive();
    ASSERT_EQ(missing.size(), 2u);
    EXPECT_EQ(missing[0], "common.cancel");
    EXPECT_EQ(missing[1], "hud.progress");

    EXPECT_EQ(catalog_set.Format("hud.progress", {{"count", "2"}, {"total", "5"}}), "2 / 5");
    EXPECT_EQ(FormatLocalizedTemplate("{{literal}} {known} {unknown}", {{"known", "ok"}}),
              "{literal} ok {unknown}");
}

TEST(LocalizationTest, PseudoLocaleIsDeterministicAndPreservesPlaceholders) {
    const std::string source = "Find a creature, then press {key} to raise your camera";
    const std::string first = GeneratePseudoLocale(source);
    const std::string second = GeneratePseudoLocale(source);

    EXPECT_EQ(first, second);
    ASSERT_GE(first.size(), 2u);
    EXPECT_EQ(first.front(), '[');
    EXPECT_EQ(first.back(), ']');
    EXPECT_NE(first.find("{key}"), std::string::npos);

    const std::size_t source_chars = Utf8CodepointCount(source);
    const std::size_t pseudo_chars = Utf8CodepointCount(first);
    EXPECT_GE(pseudo_chars, source_chars + source_chars / 4u);
    EXPECT_GT(first.size(), pseudo_chars); // Contains multi-byte accented Latin glyphs.

    LocaleCatalog base;
    std::string error;
    ASSERT_TRUE(LocaleCatalog::LoadFromFile(ShippedBaseLocalePath(), base, error)) << error;
    LocalizationCatalogSet catalog_set;
    catalog_set.SetBase(base);
    catalog_set.SetPseudoLocale(true);
    EXPECT_EQ(catalog_set.ActiveLocaleTag(), "qps-ploc");
    const std::string_view resolved = catalog_set.Resolve("accessibility.preview_secondary");
    EXPECT_NE(resolved.find("{key}"), std::string_view::npos);
    EXPECT_EQ(resolved.front(), '[');
    EXPECT_EQ(resolved.back(), ']');
}

TEST(AccessibilityModelTest, ClampsScalingAndMotionControlsSafely) {
    const float nan_value = std::numeric_limits<float>::quiet_NaN();
    const float inf_value = std::numeric_limits<float>::infinity();

    EXPECT_FLOAT_EQ(ClampUiScale(0.1f), 0.5f);
    EXPECT_FLOAT_EQ(ClampUiScale(4.0f), 2.5f);
    EXPECT_FLOAT_EQ(ClampUiScale(nan_value), 1.0f);
    EXPECT_FLOAT_EQ(ClampUiScale(inf_value), 1.0f);

    EXPECT_FLOAT_EQ(ClampTextScale(0.2f), 0.75f);
    EXPECT_FLOAT_EQ(ClampTextScale(3.0f), 2.0f);
    EXPECT_FLOAT_EQ(ClampTextScale(nan_value), 1.0f);

    EXPECT_FLOAT_EQ(ClampSubtitleScale(0.1f), 0.75f);
    EXPECT_FLOAT_EQ(ClampSubtitleScale(5.0f), 2.0f);
    EXPECT_FLOAT_EQ(ClampSubtitleScale(nan_value), 1.0f);

    EXPECT_FLOAT_EQ(ClampCameraShakeScale(-0.5f), 0.0f);
    EXPECT_FLOAT_EQ(ClampCameraShakeScale(2.0f), 1.0f);
    EXPECT_FLOAT_EQ(ClampCameraShakeScale(nan_value), 0.0f);

    AccessibilitySettings settings;
    settings.locale.clear();
    settings.ui_scale = 9.0f;
    settings.text_scale = 0.1f;
    settings.camera_shake_scale = 0.8f;
    settings.reduced_motion = true;
    settings.Normalize();

    EXPECT_EQ(settings.locale, "en-US");
    EXPECT_FLOAT_EQ(settings.ui_scale, 2.5f);
    EXPECT_FLOAT_EQ(settings.text_scale, 0.75f);
    EXPECT_FLOAT_EQ(settings.EffectiveCameraShakeScale(), 0.0f);

    settings.reduced_motion = false;
    EXPECT_FLOAT_EQ(settings.EffectiveCameraShakeScale(), 0.8f);
}

TEST(AccessibilityModelTest, ColorVisionPalettesMeetContrastAndDistinguishability) {
    const Theme base_theme;
    const ColorVisionPalette palettes[] = {
        ColorVisionPalette::Default,
        ColorVisionPalette::Protanopia,
        ColorVisionPalette::Deuteranopia,
        ColorVisionPalette::Tritanopia,
    };

    for (const bool high_contrast : {false, true}) {
        for (const ColorVisionPalette mode : palettes) {
            const Theme themed = BuildAccessibleTheme(base_theme, mode, high_contrast);
            double lowest_ratio = 0.0;
            std::string failing_pair;
            EXPECT_TRUE(VerifyThemeContrast(themed, lowest_ratio, failing_pair))
                << "palette=" << ColorVisionPaletteId(mode) << " hc=" << high_contrast
                << " failing=" << failing_pair << " ratio=" << lowest_ratio;

            if (mode != ColorVisionPalette::Default) {
                RgbColor accent;
                RgbColor highlight;
                ASSERT_TRUE(ParseHexColor(themed.colors.at("accent"), accent));
                ASSERT_TRUE(ParseHexColor(themed.colors.at("highlight"), highlight));
                const RgbColor sim_accent = SimulateColorVision(accent, mode);
                const RgbColor sim_highlight = SimulateColorVision(highlight, mode);
                EXPECT_GT(ColorDistanceSrgb(sim_accent, sim_highlight), 0.25)
                    << "palette=" << ColorVisionPaletteId(mode);
            }
        }
    }

    ColorVisionPalette parsed = ColorVisionPalette::Default;
    EXPECT_TRUE(ParseColorVisionPalette("deuteranopia", parsed));
    EXPECT_EQ(parsed, ColorVisionPalette::Deuteranopia);
    EXPECT_FALSE(ParseColorVisionPalette("unknown_mode", parsed));
}

TEST(AccessibilityModelTest, NegativeLowContrastThemeIsRejected) {
    Theme bad_theme;
    bad_theme.colors["ink"] = "#222222";
    bad_theme.colors["paper"] = "#181818";

    double lowest_ratio = 0.0;
    std::string failing_pair;
    EXPECT_FALSE(VerifyThemeContrast(bad_theme, lowest_ratio, failing_pair));
    EXPECT_EQ(failing_pair, "ink/paper");
    EXPECT_LT(lowest_ratio, 4.5);

    Theme invalid_hex;
    invalid_hex.colors["ink"] = "not-a-color";
    EXPECT_FALSE(VerifyThemeContrast(invalid_hex, lowest_ratio, failing_pair));
    EXPECT_NE(failing_pair.find("invalid hex"), std::string::npos);

    RgbColor white;
    RgbColor black;
    ASSERT_TRUE(ParseHexColor("#ffffff", white));
    ASSERT_TRUE(ParseHexColor("#000000", black));
    EXPECT_NEAR(ContrastRatio(white, black), 21.0, 0.05);
}

TEST(AccessibilityModelTest, SubtitleQueueEnforcesBoundsPriorityAndExpiry) {
    SubtitleQueue queue(2u);
    EXPECT_EQ(queue.Capacity(), 2u);
    EXPECT_EQ(queue.Push(CueCategory::Ambient, "", "   \n\t ", 3.0), 0u);

    const std::uint64_t id_low =
        queue.Push(CueCategory::Weather, "", "Rain begins\nto fall", 0.2, 0);
    ASSERT_NE(id_low, 0u);
    EXPECT_DOUBLE_EQ(queue.ActiveCues()[0].duration_s, 1.0);
    EXPECT_EQ(queue.ActiveCues()[0].text, "Rain begins to fall");

    const std::uint64_t id_high =
        queue.Push(CueCategory::Alert, "Guide", "Watch the ridge", 99.0, 5);
    ASSERT_NE(id_high, 0u);
    EXPECT_DOUBLE_EQ(queue.ActiveCues()[1].duration_s, 12.0);
    EXPECT_EQ(FormatSubtitleCue(queue.ActiveCues()[1], true), "[Alert] Guide: Watch the ridge");
    EXPECT_EQ(FormatSubtitleCue(queue.ActiveCues()[1], false), "[Alert] Watch the ridge");

    // Lower-priority cue must not evict higher-priority active cues.
    EXPECT_EQ(queue.Push(CueCategory::Ambient, "", "Wind", 3.0, -1), 0u);
    EXPECT_EQ(queue.ActiveCues().size(), 2u);

    // Equal or higher priority evicts the lowest-priority active cue (id_low).
    const std::uint64_t id_wildlife =
        queue.Push(CueCategory::Wildlife, "Grovestrider", "Low call in the canopy", 4.0, 1);
    ASSERT_NE(id_wildlife, 0u);
    ASSERT_EQ(queue.ActiveCues().size(), 2u);
    EXPECT_EQ(queue.ActiveCues()[0].id, id_high);
    EXPECT_EQ(queue.ActiveCues()[1].id, id_wildlife);

    queue.Advance(-2.0);
    queue.Advance(std::numeric_limits<double>::quiet_NaN());
    EXPECT_EQ(queue.ActiveCues().size(), 2u);

    queue.Advance(4.5);
    ASSERT_EQ(queue.ActiveCues().size(), 1u);
    EXPECT_EQ(queue.ActiveCues()[0].id, id_high);

    queue.Clear();
    EXPECT_TRUE(queue.ActiveCues().empty());
}

TEST(AccessibilityModelTest, TimedSubtitleRevealsWordsInOrderAndUntimedStaysWhole) {
    SubtitleQueue queue;
    // Four words, timing for three: the fourth appears together with the third.
    ASSERT_NE(queue.PushTimed(CueCategory::Dialogue, "", "aa bb cc dd", 2.0, {0.0, 0.5, 1.0}), 0u);
    ASSERT_NE(queue.Push(CueCategory::Dialogue, "", "aa bb cc dd", 2.0), 0u);
    const auto shown = [&](std::size_t index) {
        return FormatSubtitleCue(queue.ActiveCues()[index], false);
    };
    EXPECT_EQ(shown(0), "[Dialogue] aa");
    EXPECT_TRUE(queue.ActiveCues()[1].word_reveal_s.empty());
    EXPECT_EQ(shown(1), "[Dialogue] aa bb cc dd");

    queue.Advance(0.6);
    EXPECT_EQ(shown(0), "[Dialogue] aa bb");
    queue.Advance(0.5);
    EXPECT_EQ(shown(0), "[Dialogue] aa bb cc dd");
    EXPECT_EQ(shown(1), "[Dialogue] aa bb cc dd");
}

TEST(AccessibilityModelTest, TimedSubtitleEndsWithItsWindowEvenWhenShorterThanTheUntimedMinimum) {
    SubtitleQueue queue;
    EXPECT_EQ(queue.PushTimed(CueCategory::Dialogue, "", "aa bb", 0.0, {0.0, 0.1}), 0u);
    EXPECT_EQ(queue.PushTimed(CueCategory::Dialogue, "", "aa bb", -1.0, {0.0, 0.1}), 0u);
    ASSERT_NE(queue.PushTimed(CueCategory::Dialogue, "", "aa bb", 0.4, {0.0, 9.0}), 0u);
    EXPECT_DOUBLE_EQ(queue.ActiveCues()[0].duration_s, 0.4);
    // A time past the window is pulled back into it, so the last word still shows before the end.
    EXPECT_LE(queue.ActiveCues()[0].word_reveal_s.back(), 0.4);
    queue.Advance(0.39);
    ASSERT_EQ(queue.ActiveCues().size(), 1u);
    queue.Advance(0.02);
    EXPECT_TRUE(queue.ActiveCues().empty());
}

TEST(AccessibilityModelTest, RebindableControlsVerificationRejectsConflictsAndMissingActions) {
    std::map<std::string, int> bindings = {
        {"MoveForward", 87},
        {"MoveBack", 83},
        {"Jump", 32},
        {"ToggleFreeCamera", 80},
    };
    const std::vector<std::string> required = {
        "MoveForward",
        "MoveBack",
        "Jump",
        "ToggleFreeCamera",
    };

    EXPECT_TRUE(VerifyRebindableControls(bindings, required).empty());

    std::string error;
    EXPECT_FALSE(RebindAction(bindings, "Jump", 87, error));
    EXPECT_NE(error.find("MoveForward"), std::string::npos);
    EXPECT_TRUE(RebindAction(bindings, "Jump", 74, error)) << error;
    EXPECT_EQ(bindings["Jump"], 74);

    bindings["Sprint"] = 87;
    bindings["Screenshot"] = 0;
    const auto issues =
        VerifyRebindableControls(bindings, {"MoveForward", "Screenshot", "UnboundAction"});
    EXPECT_EQ(issues.size(), 3u);
}

} // namespace
